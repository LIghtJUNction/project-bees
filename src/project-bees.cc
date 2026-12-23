#include "project-bees-control.h"
#include "crucible/city.h"
#include "crucible/fd.h"
#include "crucible/fs.h"
#include "crucible/openat2.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdlib>
#include <dirent.h>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <fts.h>
#include <functional>
#include <getopt.h>
#include <iomanip>
#include <iostream>
#include <linux/btrfs.h>
#include <linux/magic.h>
#include <map>
#include <memory>
#include <mntent.h>
#include <optional>
#include <set>
#include <sqlite3.h>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <sys/file.h>
#include <sys/vfs.h>
#include <thread>
#include <tuple>
#include <vector>

namespace {

using crucible::Fd;
using std::string;
using Integer = sqlite3_int64;
namespace fs = std::filesystem;

constexpr size_t chunk_size = 128 * 1024;
constexpr Integer max_dedup_size = 4 * 1024 * 1024;
volatile sig_atomic_t stopping = 0;

void stop(int)
{
	stopping = 1;
}

void control_marker(const string &path)
{
	Fd fd = open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
	if (!fd) throw std::system_error(errno, std::generic_category(), "write scan control");
	crucible::write_or_die(fd, "paused\n");
}
// All control marker changes and the transient daemon-lock probe use this
// guard. Startup must take the same guard before testing the daemon lock.
Fd lock_scan_control(const string &state)
{
	Fd guard = open((state + "/control.lock").c_str(), O_CREAT | O_CLOEXEC | O_NOFOLLOW | O_RDWR, 0600);
	if (!guard || flock(guard, LOCK_EX) < 0) throw std::runtime_error("cannot lock scan control");
	return guard;
}

struct IoBudget {
	unsigned max_scan_ops = 0;
	unsigned max_dedup_ops = 0;
	double psi_limit = 0.0;
};

class IoPacer {
	using Clock = std::chrono::steady_clock;

	struct Bucket {
		unsigned rate = 0;
		double burst = 1.0;
		double tokens = 1.0;
		Clock::time_point last = Clock::now();

		Bucket() = default;
		Bucket(unsigned ops_per_sec, double max_burst)
			: rate(ops_per_sec), burst(max_burst), tokens(max_burst), last(Clock::now()) {}

		std::chrono::milliseconds take()
		{
			if (!rate) {
				return std::chrono::milliseconds(0);
			}
			const auto now = Clock::now();
			const double elapsed = std::chrono::duration<double>(now - last).count();
			last = now;
			tokens = std::min(burst, tokens + elapsed * static_cast<double>(rate));
			if (tokens >= 1.0) {
				tokens -= 1.0;
				return std::chrono::milliseconds(0);
			}
			const double need = (1.0 - tokens) / static_cast<double>(rate);
			// Reserve this operation before sleeping; otherwise the next
			// caller can spend the same replenished token a second time.
			tokens -= 1.0;
			return std::chrono::milliseconds(std::max<long>(1, static_cast<long>(std::ceil(need * 1000.0))));
		}
	};

	struct PsiSample {
		double some_avg10 = 0.0;
		double full_avg10 = 0.0;
		uint64_t some_total = 0;
		uint64_t full_total = 0;
		bool valid = false;
	};

	IoBudget budget;
	Bucket scan_bucket;
	Bucket dedup_bucket;
	bool psi_available = true;
	bool have_prev_psi = false;
	PsiSample prev_psi {};
	Clock::time_point last_psi_check {};
	double last_pressure = 0.0;
	uint64_t backoff_ms = 0;

	static bool parse_psi_line(std::string_view line, double &avg10, uint64_t &total)
	{
		const auto avg_pos = line.find("avg10=");
		const auto total_pos = line.find("total=");
		if (avg_pos == line.npos || total_pos == line.npos) {
			return false;
		}
		char *end = nullptr;
		const string avg_str(line.substr(avg_pos + 6));
		const double parsed_avg = std::strtod(avg_str.c_str(), &end);
		if (end == avg_str.c_str()) {
			return false;
		}
		const string total_str(line.substr(total_pos + 6));
		const unsigned long long parsed_total = std::strtoull(total_str.c_str(), &end, 10);
		if (end == total_str.c_str()) {
			return false;
		}
		avg10 = parsed_avg;
		total = parsed_total;
		return true;
	}

	PsiSample read_io_psi()
	{
		PsiSample sample;
		std::ifstream file("/proc/pressure/io");
		if (!file) {
			psi_available = false;
			return sample;
		}
		string line;
		bool have_some = false, have_full = false;
		while (std::getline(file, line)) {
			if (line.compare(0, 5, "some ") == 0) {
				have_some = parse_psi_line(line, sample.some_avg10, sample.some_total);
			} else if (line.compare(0, 5, "full ") == 0) {
				have_full = parse_psi_line(line, sample.full_avg10, sample.full_total);
			}
		}
		sample.valid = have_some && have_full;
		return sample;
	}

	double current_pressure()
	{
		if (budget.psi_limit <= 0.0 || !psi_available) {
			return 0.0;
		}
		const auto now = Clock::now();
		if (have_prev_psi && now - last_psi_check < std::chrono::milliseconds(200)) {
			return last_pressure;
		}
		const auto sample = read_io_psi();
		if (!sample.valid) {
			return 0.0;
		}
		double pressure = std::max(sample.full_avg10, sample.some_avg10 * 0.5);
		if (have_prev_psi) {
			const auto wall_us = std::chrono::duration_cast<std::chrono::microseconds>(now - last_psi_check).count();
			if (wall_us > 0) {
				if (sample.full_total >= prev_psi.full_total) {
					const double full_instant = 100.0 * static_cast<double>(sample.full_total - prev_psi.full_total) /
						static_cast<double>(wall_us);
					pressure = std::max(pressure, full_instant);
				}
				if (sample.some_total >= prev_psi.some_total) {
					const double some_instant = 100.0 * static_cast<double>(sample.some_total - prev_psi.some_total) /
						static_cast<double>(wall_us);
					pressure = std::max(pressure, some_instant * 0.5);
				}
			}
		}
		prev_psi = sample;
		have_prev_psi = true;
		last_psi_check = now;
		last_pressure = pressure;
		return pressure;
	}

	void sleep_interruptible(std::chrono::milliseconds duration, const std::function<void()> &on_sleep)
	{
		if (duration.count() <= 0 || stopping) {
			return;
		}
		if (on_sleep && duration >= std::chrono::milliseconds(50)) {
			on_sleep();
		}
		const auto end = Clock::now() + duration;
		while (!stopping) {
			const auto now = Clock::now();
			if (now >= end) {
				break;
			}
			const auto step = std::min(std::chrono::milliseconds(25),
				std::chrono::duration_cast<std::chrono::milliseconds>(end - now));
			std::this_thread::sleep_for(step.count() > 0 ? step : std::chrono::milliseconds(1));
		}
	}

	void pace(Bucket &bucket, const std::function<void()> &on_sleep)
	{
		if (stopping) {
			return;
		}
		// Pressure is a gate, not merely a fixed delay. Use hysteresis
		// to avoid repeatedly waking as PSI oscillates at the threshold.
		if (budget.psi_limit > 0.0 && current_pressure() >= budget.psi_limit) {
			const auto begin = Clock::now();
			do {
				sleep_interruptible(std::chrono::milliseconds(250), on_sleep);
			} while (!stopping && current_pressure() >= budget.psi_limit * 0.7);
			backoff_ms += static_cast<uint64_t>(
				std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - begin).count());
		}
		if (!stopping) {
			sleep_interruptible(bucket.take(), on_sleep);
		}
	}

public:
	explicit IoPacer(IoBudget cfg = {})
		: budget(cfg),
		  scan_bucket(cfg.max_scan_ops, cfg.max_scan_ops ? std::min(16.0, static_cast<double>(cfg.max_scan_ops)) : 1.0),
		  dedup_bucket(cfg.max_dedup_ops, cfg.max_dedup_ops ? std::min(2.0, static_cast<double>(cfg.max_dedup_ops)) : 1.0)
	{}

	bool enabled() const
	{
		return budget.max_scan_ops > 0 || budget.max_dedup_ops > 0 || budget.psi_limit > 0.0;
	}

	void reset_stats() { backoff_ms = 0; }
	Integer backoff_seconds() const { return static_cast<Integer>(backoff_ms / 1000); }

	void pace_scan(const std::function<void()> &on_sleep = {}) { pace(scan_bucket, on_sleep); }
	void pace_dedup(const std::function<void()> &on_sleep = {}) { pace(dedup_bucket, on_sleep); }
};

Fd open_path(const string &path, int flags, int dir = AT_FDCWD)
{
	open_how how {};
	how.flags = flags | O_CLOEXEC | O_NONBLOCK;
	how.resolve = RESOLVE_NO_SYMLINKS;
	return openat2(dir, path.c_str(), &how, sizeof(how));
}

bool is_entry(int dir, const char *name, mode_t type)
{
	struct stat st {};
	return fstatat(dir, name, &st, AT_SYMLINK_NOFOLLOW) == 0 &&
		(st.st_mode & S_IFMT) == type;
}

bool git_directory(int fd)
{
	return fd >= 0 && is_entry(fd, "HEAD", S_IFREG) &&
		is_entry(fd, "objects", S_IFDIR) &&
		(is_entry(fd, "refs", S_IFDIR) || is_entry(fd, "reftable", S_IFDIR));
}

bool git_repository(int fd)
{
	if (git_directory(fd)) {
		return true;
	}
	struct stat st {};
	if (fstatat(fd, ".git", &st, AT_SYMLINK_NOFOLLOW) != 0) {
		return false;
	}
	if (S_ISDIR(st.st_mode)) {
		Fd metadata = open_path(".git", O_RDONLY | O_DIRECTORY, fd);
		return git_directory(metadata);
	}
	if (!S_ISREG(st.st_mode)) {
		return false;
	}

	Fd gitfile = open_path(".git", O_RDONLY, fd);
	std::array<char, 4096> data;
	const auto size = pread(gitfile, data.data(), data.size(), 0);
	if (size <= 8 || size == static_cast<ssize_t>(data.size())) {
		return false;
	}

	const std::string_view line(data.data(), size);
	if (line.substr(0, 8) != "gitdir: " || line.find('\0') != line.npos) {
		return false;
	}
	const auto end = line.find_last_not_of("\r\n");
	Fd metadata = open_path(string(line.substr(8, end - 7)), O_RDONLY | O_DIRECTORY, fd);
	return git_directory(metadata) ||
		(static_cast<int>(metadata) >= 0 && is_entry(metadata, "HEAD", S_IFREG) &&
			is_entry(metadata, "commondir", S_IFREG));
}

bool ascii_equal(std::string_view a, std::string_view b)
{
	return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [](char x, char y) {
		const auto lower = [](char c) { return c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c; };
		return lower(x) == lower(y);
	});
}

bool backup_delimiter(char c)
{
	return c == '.' || c == '-' || c == '_' || c == ' ';
}

bool backup_container(std::string_view name)
{
	if (!name.empty() && name.front() == '.') {
		name.remove_prefix(1);
	}
	return ascii_equal(name, "backup") || ascii_equal(name, "backups") ||
		ascii_equal(name, "bak") || name == "备份";
}

std::string_view without_backup_date(std::string_view name)
{
	// Dates qualify a backup marker; an ordinary dated name is not itself a backup.
	if (name.empty() || name.back() < '0' || name.back() > '9') {
		return name;
	}
	for (size_t start = 1; start < name.size(); ++start) {
		if (!backup_delimiter(name[start - 1])) {
			continue;
		}
		string digits;
		for (const char c : name.substr(start)) {
			if (c >= '0' && c <= '9') {
				digits += c;
			} else if (!backup_delimiter(c) && c != ':' && c != 'T' && c != 't') {
				digits.clear();
				break;
			}
		}
		if (digits.size() != 8 && digits.size() != 14) {
			continue;
		}
		const auto number = [&](size_t offset, size_t length) {
			unsigned result = 0;
			for (const char c : std::string_view(digits).substr(offset, length)) {
				result = result * 10 + c - '0';
			}
			return result;
		};
		if (number(0, 4) >= 1900 && number(0, 4) <= 2999 &&
			number(4, 2) >= 1 && number(4, 2) <= 12 && number(6, 2) >= 1 && number(6, 2) <= 31 &&
			(digits.size() == 8 || (number(8, 2) < 24 && number(10, 2) < 60 && number(12, 2) < 60))) {
			return name.substr(0, start - 1);
		}
	}
	return name;
}

bool backup_name(std::string_view name, string *original = nullptr)
{
	name = without_backup_date(name);
	std::string_view base;
	bool matched = backup_container(name);
	if (!matched && name.size() > 1 && name.back() == '~') {
		base = name.substr(0, name.size() - 1);
		matched = true;
	}
	for (const auto suffix : {".bak", ".backup", ".old", ".orig", ".save"}) {
		const auto length = std::char_traits<char>::length(suffix);
		if (!matched && name.size() > length && ascii_equal(name.substr(name.size() - length), suffix)) {
			base = name.substr(0, name.size() - length);
			matched = true;
		}
	}
	for (const auto marker : {"backup", "backups", "bak", "备份"}) {
		const auto length = std::char_traits<char>::length(marker);
		if (matched || name.size() <= length) {
			continue;
		}
		if (ascii_equal(name.substr(0, length), marker) && backup_delimiter(name[length])) {
			base = name.substr(length + 1);
			matched = true;
		} else if (ascii_equal(name.substr(name.size() - length), marker) &&
			backup_delimiter(name[name.size() - length - 1])) {
			base = name.substr(0, name.size() - length - 1);
			matched = true;
		}
	}
	if (original) {
		*original = base == "." || base == ".." ? string() : string(base);
	}
	return matched;
}

string backup_original_name(int dir, std::string_view backup, mode_t type)
{
	string original;
	if (!backup_name(backup, &original) || original.empty()) {
		return {};
	}
	// A dated original is still an exact sibling; strip a date only as a fallback.
	if (is_entry(dir, original.c_str(), type)) {
		return original;
	}
	const string undated(without_backup_date(original));
	return undated != original && !undated.empty() && undated != "." && undated != ".." &&
		is_entry(dir, undated.c_str(), type) ? undated : string();
}

string readme_marker(int dir)
{
	for (const auto *name : {"README.md", "readme.md", "Readme.md", "README.MD"}) {
		if (is_entry(dir, name, S_IFREG)) {
			return name;
		}
	}
	const int copy = openat(dir, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (copy < 0) {
		return {};
	}
	const auto close_directory = [](DIR *value) { closedir(value); };
	std::unique_ptr<DIR, decltype(close_directory)> entries(fdopendir(copy), close_directory);
	if (!entries) {
		close(copy);
		return {};
	}
	while (const auto *entry = readdir(entries.get())) {
		if (ascii_equal(entry->d_name, "README.md") && is_entry(dir, entry->d_name, S_IFREG)) {
			return entry->d_name;
		}
	}
	return {};
}

string build_manifest(int dir)
{
	for (const auto *name : {"Makefile", "package.json", "pom.xml", "build.gradle",
		"build.gradle.kts", "pubspec.yaml", "CMakeLists.txt", "build.zig", "meson.build",
		"Cargo.toml", "pyproject.toml", "setup.py", "composer.json", "go.mod", "Gemfile",
		"Package.swift", "mix.exs", "rebar.config"}) {
		if (is_entry(dir, name, S_IFREG)) {
			return name;
		}
	}
	const int copy = fcntl(dir, F_DUPFD_CLOEXEC, 0);
	if (copy < 0) {
		return {};
	}
	const auto close_directory = [](DIR *value) { closedir(value); };
	std::unique_ptr<DIR, decltype(close_directory)> entries(fdopendir(copy), close_directory);
	if (!entries) {
		close(copy);
		return {};
	}
	while (const auto *entry = readdir(entries.get())) {
		const std::string_view name(entry->d_name);
		const auto dot = name.find_last_of('.');
		if (dot != name.npos) {
			const auto suffix = name.substr(dot);
			if ((suffix == ".csproj" || suffix == ".fsproj" || suffix == ".vbproj" || suffix == ".vcxproj") &&
				is_entry(dir, entry->d_name, S_IFREG)) {
				return string(name);
			}
		}
	}
	return {};
}

bool artifact_name(std::string_view name)
{
	for (const auto *candidate : {"target", "node_modules", "bower_components",
		".venv", "venv", "site-packages", "__pycache__", ".tox", ".nox", ".mypy_cache",
		".pytest_cache", ".ruff_cache", ".next", ".nuxt", ".svelte-kit", ".angular",
		".parcel-cache", ".turbo", ".yarn", ".gradle", ".dart_tool", "Pods", ".build", "_build",
		".zig-cache", "zig-cache", "zig-out", "zig-pkg",
		".stack-work", "dist-newstyle", "_opam",
		".terraform", ".pixi", ".direnv"}) {
		if (name == candidate) {
			return true;
		}
	}
	return false;
}

string artifact_marker(std::string_view name, int dir, const string *readme)
{
	for (const auto *marker : {"pyvenv.cfg", "CMakeCache.txt"}) {
		if (is_entry(dir, marker, S_IFREG)) {
			return marker;
		}
	}
	if (readme && !readme->empty()) {
		return *readme;
	}
	for (const auto *candidate : {"build", "dist", "bin", "obj", "out", "artifacts", "vendor", "deps"}) {
		if (name == candidate) {
			const auto marker = build_manifest(dir);
			if (!marker.empty()) {
				return marker;
			}
			Fd parent = open_path("..", O_RDONLY | O_DIRECTORY, dir);
			const auto parent_marker = static_cast<int>(parent) >= 0 ? build_manifest(parent) : string();
			if (!parent_marker.empty()) {
				return "../" + parent_marker;
			}
			break;
		}
	}
	return readme ? string() : readme_marker(dir);
}

string identity(const struct stat &st)
{
	return std::to_string(st.st_dev) + "/" + std::to_string(st.st_ino);
}

struct Repository {
	string path;
	string key;
	string fsid;
	size_t sector_size = 0;
};

using Mounts = std::map<string, bool>;

bool writable_btrfs(int fd)
{
	struct statfs info {};
	return fstatfs(fd, &info) == 0 && info.f_type == BTRFS_SUPER_MAGIC &&
		!(info.f_flags & ST_RDONLY);
}

Mounts read_mounts()
{
	std::unique_ptr<FILE, decltype(&endmntent)> mounts(setmntent("/proc/self/mounts", "r"), endmntent);
	if (!mounts) {
		throw std::runtime_error("cannot read /proc/self/mounts");
	}

	Mounts result;
	while (auto *mount = getmntent(mounts.get())) {
		result[mount->mnt_dir] = string(mount->mnt_type) == "btrfs" &&
			!hasmntopt(mount, "ro");
	}
	return result;
}

bool within(const string &path, const string &root)
{
	return path == root || root == "/" ||
		(path.compare(0, root.size(), root) == 0 && path[root.size()] == '/');
}

string absolute_directory(const string &path)
{
	if (path.empty() || !fs::path(path).is_absolute()) {
		return {};
	}
	auto result = fs::path(path).lexically_normal().string();
	while (result.size() > 1 && result.back() == '/') {
		result.pop_back();
	}
	return result;
}

string environment_directory(const char *name, const string &fallback)
{
	const auto *value = std::getenv(name);
	const auto configured = value ? absolute_directory(value) : string();
	return configured.empty() ? fallback : configured;
}

string child_directory(const string &parent, const char *child)
{
	return parent.empty() ? string() : (fs::path(parent) / child).string();
}

std::string_view parent_directory(std::string_view path)
{
	const auto slash = path.find_last_of('/');
	return slash == path.npos ? std::string_view() : path.substr(0, slash ? slash : 1);
}

enum class ManagedScope { none, container, version };

class ScanPolicy {
	struct Marker {
		string identity;
		string name;
	};
	std::vector<string> priority;
	std::set<string, std::less<>> storage;
	std::set<string, std::less<>> containers;
	std::map<string, unsigned, std::less<>> managed;
	std::set<string, std::less<>> file_containers;
	std::set<string, std::less<>> limits;
	mutable std::map<string, Marker, std::less<>> markers;
	mutable std::set<string, std::less<>> observed_scopes;
	mutable std::set<string, std::less<>> rejected_scopes;

	void prioritize(const string &path)
	{
		if (!path.empty() && std::find(priority.begin(), priority.end(), path) == priority.end()) {
			priority.push_back(path);
		}
	}

	void add(const string &path, bool container = true)
	{
		auto normalized = absolute_directory(path);
		if (!normalized.empty()) {
			if (container) {
				containers.insert(normalized);
			}
			if (storage.insert(normalized).second) {
				prioritize(normalized);
			}
		}
	}

	void add_managed(const string &path, unsigned depth)
	{
		const auto normalized = absolute_directory(path);
		if (!normalized.empty()) {
			managed[normalized] = depth;
			prioritize(normalized);
		}
	}

	void add_files(const string &path)
	{
		const auto normalized = absolute_directory(path);
		if (!normalized.empty()) {
			file_containers.insert(normalized);
			prioritize(normalized);
		}
	}

	static std::string_view managed_boundary(std::string_view directory, std::string_view base, unsigned depth)
	{
		auto end = base.size();
		for (unsigned level = 0; level < depth && end < directory.size(); ++level) {
			const auto start = end + (end == 1 ? 0 : 1);
			// Manager metadata and temporary directories are not installed versions.
			if (directory[start] == '.') {
				break;
			}
			const auto slash = directory.find('/', start);
			end = slash == directory.npos ? directory.size() : slash;
		}
		return directory.substr(0, end);
	}

public:
	explicit ScanPolicy(const std::vector<string> &extra_priority_roots = {}, const std::vector<string> &roots = {})
		: limits(roots.begin(), roots.end())
	{
		for (const auto &path : extra_priority_roots) {
			add(fs::absolute(path).string(), false);
		}
		const auto home = environment_directory("HOME", {});
		const auto cache = environment_directory("XDG_CACHE_HOME", child_directory(home, ".cache"));
		const auto data = environment_directory("XDG_DATA_HOME", child_directory(home, ".local/share"));
		const auto config = environment_directory("XDG_CONFIG_HOME", child_directory(home, ".config"));
		const auto state = environment_directory("XDG_STATE_HOME", child_directory(home, ".local/state"));
		const auto cargo = environment_directory("CARGO_HOME", child_directory(home, ".cargo"));
		const auto rustup = environment_directory("RUSTUP_HOME", child_directory(home, ".rustup"));
		const auto gradle = environment_directory("GRADLE_USER_HOME", child_directory(home, ".gradle"));
		const auto bundle = environment_directory("BUNDLE_USER_HOME", child_directory(home, ".bundle"));
		const auto mise = environment_directory("MISE_DATA_DIR", child_directory(data, "mise"));
		const auto asdf = environment_directory("ASDF_DATA_DIR", child_directory(home, ".asdf"));
		const auto rye = environment_directory("RYE_HOME", child_directory(home, ".rye"));
		const auto mamba = environment_directory("MAMBA_ROOT_PREFIX", child_directory(home, "micromamba"));
		const auto android = environment_directory("ANDROID_HOME",
			environment_directory("ANDROID_SDK_ROOT", child_directory(home, "Android/Sdk")));
		const auto steam = child_directory(data, "Steam/steamapps");
		const auto nvm_config = environment_directory("XDG_CONFIG_HOME", {});
		const auto nvm = environment_directory("NVM_DIR", nvm_config.empty() ?
			child_directory(home, ".nvm") : child_directory(nvm_config, "nvm"));
		// Explicit early passes for conventional developer and agent worktree locations.
		// Prioritize traversal without admitting unrelated files in a generic container;
		// actual Git/README/artifact scope checks still determine ownership.
		for (const auto *name : {"worktrees", ".worktrees", "Worktrees", "worktree",
			"Projects", "projects", "work", "workspace", "workspaces", "src", "code",
			"dev", "Development", "git", "repos", "GitHub", "github",
			"Documents/GITHUB", "Documents/GitHub", "Documents/Projects"}) {
			prioritize(child_directory(home, name));
		}
		// Agent homes mix non-Git application data with linked checkouts.
		// Admit the whole home while letting each nested checkout own its files.
		for (const auto *name : {".agents", ".antigravity", ".augment", ".claude",
			".cline", ".codex", ".continue", ".copilot", ".crush", ".cursor", ".gemini",
			".kilocode", ".kiro", ".lmstudio", ".ollama", ".openclaw", ".opencode",
			".pi", ".pixel-agents", ".qwen", ".roo", ".windsurf"}) {
			const auto agent = child_directory(home, name);
			prioritize(child_directory(agent, "worktrees"));
			prioritize(child_directory(agent, "worktree"));
			prioritize(child_directory(agent, "workspaces"));
			add(agent);
		}
		for (const auto *name : {"CODEX_HOME", "CLAUDE_CONFIG_DIR", "PI_CODING_AGENT_DIR"}) {
			const auto agent = environment_directory(name, {});
			prioritize(child_directory(agent, "worktrees"));
			prioritize(child_directory(agent, "worktree"));
			prioritize(child_directory(agent, "workspaces"));
			add(agent);
		}
		add(environment_directory("OLLAMA_MODELS", {}));
		add_managed(environment_directory("MISE_INSTALLS_DIR", child_directory(mise, "installs")), 2);
		add_managed(environment_directory("MISE_DOWNLOADS_DIR", child_directory(mise, "downloads")), 2);
		add_managed(environment_directory("UV_PYTHON_INSTALL_DIR", child_directory(data, "uv/python")), 1);
		add_managed(environment_directory("UV_TOOL_DIR", child_directory(data, "uv/tools")), 1);
		add_managed(child_directory(environment_directory("PIPX_HOME", child_directory(data, "pipx")), "venvs"), 1);
		add_managed(child_directory(nvm, "versions/node"), 1);
		add_managed(child_directory(environment_directory("FNM_DIR", child_directory(data, "fnm")), "node-versions"), 1);
		add_managed(child_directory(environment_directory("VOLTA_HOME", child_directory(home, ".volta")), "tools/image"), 2);
		add_managed(child_directory(environment_directory("PROTO_HOME", child_directory(home, ".proto")), "tools"), 2);
		add_managed(child_directory(environment_directory("PYENV_ROOT", child_directory(home, ".pyenv")), "versions"), 1);
		add_managed(child_directory(environment_directory("RBENV_ROOT", child_directory(home, ".rbenv")), "versions"), 1);
		add_managed(child_directory(environment_directory("GOENV_ROOT", child_directory(home, ".goenv")), "versions"), 1);
		add_managed(child_directory(home, "sdk"), 1);
		add_managed(child_directory(rye, "py"), 1);
		add_managed(child_directory(rye, "tools"), 1);
		add_managed(environment_directory("FVM_CACHE_PATH", child_directory(home, "fvm/versions")), 1);
		add_managed(child_directory(environment_directory("SDKMAN_DIR", child_directory(home, ".sdkman")), "candidates"), 2);
		add_managed(child_directory(asdf, "installs"), 2);
		add_managed(child_directory(asdf, "downloads"), 2);
		for (const auto &conda_envs : {
			child_directory(home, "miniconda3/envs"), child_directory(home, "anaconda3/envs"),
			child_directory(home, "miniforge3/envs"), child_directory(home, "mambaforge/envs"),
			child_directory(home, ".conda/envs"), child_directory(mamba, "envs"),
			child_directory(home, ".pixi/envs")}) {
			add_managed(conda_envs, 1);
		}
		for (const auto &ide_ext : {
			child_directory(home, ".vscode/extensions"), child_directory(home, ".vscode-oss/extensions"),
			child_directory(home, ".cursor/extensions"), child_directory(home, ".antigravity/extensions"),
			child_directory(home, ".windsurf/extensions")}) {
			add_managed(ide_ext, 1);
		}
		add_managed(child_directory(data, "JetBrains/Toolbox/apps"), 2);
		add_managed(child_directory(cache, "ms-playwright"), 1);
		add_managed(child_directory(gradle, "jdks"), 1);
		add_managed(child_directory(gradle, "wrapper/dists"), 1);
		add_managed(child_directory(android, "build-tools"), 1);
		add_managed(child_directory(android, "ndk"), 1);
		add_managed(child_directory(android, "platforms"), 1);
		add_managed(child_directory(steam, "compatdata"), 1);
		add_managed(child_directory(steam, "common"), 1);
		add_managed(child_directory(data, "bottles/bottles"), 1);
		add_managed(child_directory(data, "bottles/runners"), 1);
		add_managed(child_directory(home, ".var/app/com.usebottles.bottles/data/bottles/bottles"), 1);
		add_managed(child_directory(home, ".var/app/com.usebottles.bottles/data/bottles/runners"), 1);
		add_files(child_directory(home, ".local/bin"));
		add_files(child_directory(cargo, "bin"));
		add_files(child_directory(data, "claude/versions"));
		add(child_directory(home, ".var/app"));
		add("/var/tmp");
		add("/var/backups");
		add(child_directory(home, "Backups"));
		add(child_directory(home, "backups"));
		add(child_directory(home, "备份"));
		add("/opt");
		add(child_directory(home, "opt"));
		add(child_directory(home, ".local/opt"));
		for (const auto &path : {
			child_directory(cargo, "registry"), child_directory(cargo, "git"),
			child_directory(rustup, "toolchains"),
			environment_directory("GOMODCACHE", child_directory(home, "go/pkg/mod")),
			environment_directory("GOCACHE", child_directory(cache, "go-build")),
			child_directory(home, ".m2/repository"), child_directory(gradle, "caches"),
			child_directory(home, ".ivy2/cache"), child_directory(cache, "coursier"),
			environment_directory("NUGET_PACKAGES", child_directory(home, ".nuget/packages")),
			environment_directory("NUGET_HTTP_CACHE_PATH", child_directory(data, "NuGet/v3-cache")),
			environment_directory("UV_CACHE_DIR", child_directory(cache, "uv")),
			environment_directory("PIP_CACHE_DIR", child_directory(cache, "pip")),
			child_directory(cache, "pypoetry"),
			child_directory(home, "miniconda3/pkgs"), child_directory(home, "anaconda3/pkgs"),
			child_directory(home, "miniforge3/pkgs"), child_directory(home, "mambaforge/pkgs"),
			child_directory(home, ".conda/pkgs"), child_directory(mamba, "pkgs"),
			child_directory(cache, "rattler"),
			environment_directory("npm_config_cache", child_directory(home, ".npm")),
			environment_directory("YARN_CACHE_FOLDER", child_directory(cache, "yarn")),
			child_directory(home, ".yarn/berry"),
			child_directory(environment_directory("PNPM_HOME", child_directory(data, "pnpm")), "store"),
			child_directory(cache, "pnpm"), child_directory(cache, "node-gyp"),
			child_directory(cache, "electron"),
			child_directory(home, ".bun/install/cache"),
			environment_directory("PUB_CACHE", child_directory(home, ".pub-cache")),
			environment_directory("COMPOSER_CACHE_DIR", child_directory(cache, "composer")),
			environment_directory("BUNDLE_USER_CACHE", child_directory(bundle, "cache")),
			child_directory(home, ".gem"), child_directory(home, ".cabal/store"),
			child_directory(home, ".stack"), child_directory(home, ".julia"),
			environment_directory("OPAMROOT", child_directory(home, ".opam")),
			child_directory(home, ".hex"), child_directory(home, ".mix"),
			environment_directory("CCACHE_DIR", child_directory(cache, "ccache")),
			environment_directory("SCCACHE_DIR", child_directory(cache, "sccache")),
			child_directory(home, ".conan2/p"), child_directory(cache, "vcpkg"),
			child_directory(cache, "org.swift.swiftpm")}) {
			add(path);
		}
		add(cache);
		add(data);
		add(config);
		add(state);
	}

	std::vector<string> priority_roots(const std::vector<string> &requested) const
	{
		std::vector<string> result;
		for (const auto &path : priority) {
			if (!requested.empty() && std::none_of(requested.begin(), requested.end(),
				[&](const auto &root) { return within(path, root); })) {
				continue;
			}
			const Fd dir = open_path(path, O_RDONLY | O_DIRECTORY);
			if (writable_btrfs(dir)) {
				result.push_back(path);
			}
		}
		return result;
	}

	bool storage_scope(const string &path) const
	{
		return storage.count(path) || storage.count(parent_directory(path));
	}

	bool storage_container(const string &path) const { return containers.count(path); }

	ManagedScope managed_scope(const string &path) const
	{
		std::string_view ancestor(path);
		for (unsigned distance = 0; distance <= 2 && !ancestor.empty(); ++distance) {
			const auto found = managed.find(ancestor);
			if (found != managed.end()) {
				if (managed_boundary(path, ancestor, found->second).size() != path.size()) {
					return ManagedScope::none;
				}
				return distance < found->second ? ManagedScope::container :
					distance == found->second ? ManagedScope::version : ManagedScope::none;
			}
			if (ancestor == "/") {
				break;
			}
			ancestor = parent_directory(ancestor);
		}
		return ManagedScope::none;
	}

	bool file_scope(const string &path) const { return file_containers.count(parent_directory(path)); }

	bool allowed_path(const string &path) const
	{
		return limits.empty() || std::any_of(limits.begin(), limits.end(),
			[&](const auto &root) { return within(path, root); });
	}

	string scope_boundary(const string &path, const Mounts &mounts) const
	{
		if (file_scope(path)) {
			return path;
		}
		const auto parent = parent_directory(path);
		auto ancestor = parent;
		while (!ancestor.empty()) {
			const auto found = managed.find(ancestor);
			if (found != managed.end()) {
				const auto boundary = managed_boundary(parent, ancestor, found->second);
				// A local --root or a separate mount starts a new traversal and does
				// not inherit the version owner outside that traversal's boundary.
				for (auto entry = parent; entry.size() > boundary.size(); entry = parent_directory(entry)) {
					const auto mount = mounts.find(string(entry));
					if (limits.count(entry) || (mount != mounts.end() && mount->second)) {
						return string(entry);
					}
				}
				return string(boundary);
			}
			if (ancestor == "/") {
				break;
			}
			ancestor = parent_directory(ancestor);
		}
		return {};
	}

	void observe_scope(const string &path) const { observed_scopes.insert(path); }
	bool observed_scope(const string &path) const { return observed_scopes.count(path); }
	void reject_scope(const string &path) const { rejected_scopes.insert(path); }
	bool rejected_scope(const string &path) const { return rejected_scopes.count(path); }

	void begin_scan() const
	{
		markers.clear();
		observed_scopes.clear();
		rejected_scopes.clear();
	}

	bool artifact_scope(const string &path, int dir, const struct stat &st, const string *readme = nullptr) const
	{
		const auto name = std::string_view(path).substr(path.find_last_of('/') + 1);
		if (artifact_name(name)) {
			return true;
		}
		const auto key = identity(st);
		const string no_readme;
		const auto supplied = storage_container(path) ? &no_readme : readme;
		if (readme) {
			// The walk already has the exact README name, including unusual casing.
			// Only selected roots need evidence retained; ordinary directories do not.
			const auto marker = artifact_marker(name, dir, supplied);
			if (marker.empty()) {
				markers.erase(path);
			} else {
				markers[path] = {key, marker};
			}
			return !marker.empty();
		}
		auto [cached, inserted] = markers.try_emplace(path, Marker {key, {}});
		if (inserted || cached->second.identity != key) {
			cached->second = {key, artifact_marker(name, dir, supplied)};
		} else if (!cached->second.name.empty()) {
			if (is_entry(dir, cached->second.name.c_str(), S_IFREG)) {
				return true;
			}
			cached->second.name = artifact_marker(name, dir, supplied);
		}
		// Revalidate the precise marker on every open. A failed lookup remains
		// negative for this pass, avoiding a full directory search for every file.
		return !cached->second.name.empty() && is_entry(dir, cached->second.name.c_str(), S_IFREG);
	}
};

std::vector<string> traversal_roots(const std::vector<string> &requested, const Mounts &mounts)
{
	std::vector<string> roots = requested;
	for (const auto &[path, eligible] : mounts) {
		if (eligible && (requested.empty() ||
			std::any_of(requested.begin(), requested.end(), [&](const auto &root) { return within(path, root); }))) {
			roots.push_back(path);
		}
	}
	std::sort(roots.begin(), roots.end());
	roots.erase(std::unique(roots.begin(), roots.end()), roots.end());
	return roots;
}

struct WalkScope {
	std::shared_ptr<Repository> repo;
	bool metadata = false;
	bool storage = false;
};

bool readable_scope_directory(int fd, struct stat &st)
{
	if (fstat(fd, &st) < 0) {
		return false;
	}
	if (st.st_ino == BTRFS_FIRST_FREE_OBJECTID) {
		uint64_t flags = 0;
		return writable_btrfs(fd) && ioctl(fd, BTRFS_IOC_SUBVOL_GETFLAGS, &flags) == 0 &&
			!(flags & BTRFS_SUBVOL_RDONLY);
	}
	return true;
}

struct DirectoryNames {
	std::map<string, string, std::less<>> originals;
	string readme;
	bool has_git = false;
	bool has_head = false;
};

string qualified_backup_original(int dir, const string &path, const char *name,
	const string &state, const Mounts &mounts)
{
	string original;
	if (!backup_name(name, &original) || original.empty()) {
		return {};
	}
	const auto backup_path = (fs::path(path) / name).string();
	if (within(backup_path, state) || mounts.count(backup_path)) {
		return {};
	}
	struct stat backup {}, source {};
	if (fstatat(dir, name, &backup, AT_SYMLINK_NOFOLLOW) < 0 ||
		(!S_ISREG(backup.st_mode) && !S_ISDIR(backup.st_mode))) {
		return {};
	}
	original = backup_original_name(dir, name, backup.st_mode & S_IFMT);
	if (original.empty()) {
		return {};
	}
	const auto original_path = (fs::path(path) / original).string();
	if (within(original_path, state) || mounts.count(original_path) ||
		fstatat(dir, original.c_str(), &source, AT_SYMLINK_NOFOLLOW) < 0 ||
		(backup.st_mode & S_IFMT) != (source.st_mode & S_IFMT)) {
		return {};
	}
	if (S_ISREG(backup.st_mode)) {
		if (backup.st_nlink != 1 || source.st_nlink != 1) {
			return {};
		}
	} else if (S_ISDIR(backup.st_mode)) {
		for (const auto &candidate : {string(name), original}) {
			const Fd fd = open_path(candidate, O_RDONLY | O_DIRECTORY, dir);
			struct stat st {};
			if (!readable_scope_directory(fd, st)) {
				return {};
			}
		}
	} else {
		return {};
	}
	return original;
}

void directory_name(DirectoryNames &names, int dir, const string &path, const char *name,
	const string &state, const Mounts &mounts)
{
	const std::string_view entry(name);
	if (entry == ".git") {
		names.has_git = true;
	} else if (entry == "HEAD") {
		names.has_head = true;
	}
	if (ascii_equal(entry, "README.md") && is_entry(dir, name, S_IFREG)) {
		names.readme = name;
	}
	const auto original = qualified_backup_original(dir, path, name, state, mounts);
	if (original.empty()) {
		return;
	}
	auto [position, inserted] = names.originals.emplace(original, name);
	if (!inserted && position->second > name) {
		position->second = name;
	}
}

string original_backup(const string &path, const string &state, const Mounts &mounts)
{
	const auto parent = fs::path(path).parent_path().string();
	const Fd dir = open_path(parent, O_RDONLY | O_DIRECTORY);
	const int copy = fcntl(dir, F_DUPFD_CLOEXEC, 0);
	if (copy < 0) {
		return {};
	}
	const auto close_directory = [](DIR *value) { closedir(value); };
	std::unique_ptr<DIR, decltype(close_directory)> entries(fdopendir(copy), close_directory);
	if (!entries) {
		close(copy);
		return {};
	}
	DirectoryNames names;
	while (!stopping) {
		errno = 0;
		const auto *entry = readdir(entries.get());
		if (!entry) {
			if (errno) {
				throw std::system_error(errno, std::generic_category(), "backup siblings " + parent);
			}
			break;
		}
		directory_name(names, dir, parent, entry->d_name, state, mounts);
	}
	const auto found = names.originals.find(fs::path(path).filename().string());
	return found == names.originals.end() ? string() : found->second;
}

bool backup_storage_scope(const string &path)
{
	return backup_container(fs::path(path).parent_path().filename().string());
}

std::shared_ptr<Repository> make_scope(const string &path, int fd, const struct stat &st,
	const string &backup = {})
{
	crucible::BtrfsIoctlFsInfoArgs info;
	if (!info.do_ioctl_nothrow(fd) || !info.sectorsize || info.sectorsize > chunk_size) {
		return {};
	}
	const auto uuid = info.fsid();
	// An exact sibling witness makes an otherwise ordinary original independently
	// eligible without admitting its parent, and can be rechecked without a search.
	const auto key = identity(st) + (backup.empty() ? string() : ":" + backup);
	return std::make_shared<Repository>(Repository {
		path, key, string(uuid.begin(), uuid.end()), info.sectorsize,
	});
}

void select_scope(const string &path, int dir, const struct stat &st, const ScanPolicy &policy, WalkScope &scope,
	const string &original = {}, const DirectoryNames *children = nullptr)
{
	const auto name = std::string_view(path).substr(path.find_last_of('/') + 1);
	const bool backup = backup_name(name);
	if (scope.repo && name == ".git") {
		scope.metadata = true;
	}
	if (scope.metadata && !backup) {
		return;
	}
	const auto managed = policy.managed_scope(path);
	const bool maybe_git = !children || children->has_git || children->has_head;
	const bool git = !scope.metadata && maybe_git && git_repository(dir);
	// A README describing a known cache/application container must not collapse
	// its application scopes. Explicit project priorities retain normal markers.
	const auto *readme = children ? &children->readme : nullptr;
	const bool artifact = managed == ManagedScope::none && !git && !backup && (!scope.repo || scope.storage) &&
		policy.artifact_scope(path, dir, st, readme);
	const bool storage = managed == ManagedScope::none && !git && !backup && !artifact && (!scope.repo || scope.storage) &&
		(policy.storage_scope(path) || backup_storage_scope(path));
	const bool paired = managed == ManagedScope::none && !git && !backup && !artifact && !storage &&
		(!scope.repo || scope.storage) && !original.empty();
	if (managed != ManagedScope::none || git || backup || artifact || storage || paired) {
		if (auto selected = make_scope(path, dir, st, paired ? original : string())) {
			scope.repo = std::move(selected);
			// Only exact manager installation boundaries override an enclosing project.
			// Their version directories own their nested build/dependency directories.
			scope.storage = managed == ManagedScope::container || storage || (!git && backup_container(name));
			if (backup) {
				scope.metadata = false;
			}
		}
	}
}

bool inherit_scope(const string &root, const string &state, const ScanPolicy &policy,
	const Mounts &mounts, const std::vector<string> &boundaries, WalkScope &scope)
{
	// Enter a priority subtree with the same owner as the complete traversal.
	string boundary;
	for (const auto &path : boundaries) {
		if (within(root, path) && path.size() > boundary.size()) {
			boundary = path;
		}
	}
	if (boundary.empty()) {
		return false;
	}
	std::vector<string> ancestors;
	for (auto path = fs::path(root); path.string() != boundary;) {
		path = path.parent_path();
		ancestors.push_back(path.string());
	}
	std::reverse(ancestors.begin(), ancestors.end());
	for (const auto &path : ancestors) {
		if (within(path, state) || (path != boundary && mounts.count(path))) {
			return false;
		}
		const Fd dir = open_path(path, O_RDONLY | O_DIRECTORY);
		struct stat st {};
		if (!readable_scope_directory(dir, st) || (path == boundary && !writable_btrfs(dir))) {
			return false;
		}
		select_scope(path, dir, st, policy, scope,
			path == boundary ? string() : original_backup(path, state, mounts));
	}
	return true;
}

template <class VisitRepository, class VisitFile>
void walk(const std::vector<string> &requested, const string &state, const ScanPolicy &policy,
	VisitRepository found, VisitFile file, const std::vector<string> *complete_roots = nullptr,
	const std::set<string> *skip_roots = nullptr, const std::function<void()> &pace_dir = {},
	const std::function<void()> &walk_checkpoint = {})
{
	const auto mounts = read_mounts();
	auto roots = traversal_roots(requested, mounts);
	const auto boundaries = complete_roots ? traversal_roots(*complete_roots, mounts) : std::vector<string>();

	for (auto &root : roots) {
		Fd root_fd = open_path(root, O_RDONLY | O_DIRECTORY);
		if (!writable_btrfs(root_fd) || stopping) {
			continue;
		}
		WalkScope initial;
		if (complete_roots && !inherit_scope(root, state, policy, mounts, boundaries, initial)) {
			continue;
		}
		char *paths[] = {root.data(), nullptr};
		std::unique_ptr<FTS, decltype(&fts_close)> tree(
			fts_open(paths, FTS_PHYSICAL | FTS_NOCHDIR | FTS_NOSTAT, nullptr), fts_close);
		if (!tree) {
			throw std::runtime_error("cannot open directory walk for " + root);
		}
		std::vector<WalkScope> scopes;
		std::vector<DirectoryNames> names;
		unsigned dir_step = 0;
		while (!stopping) {
			if (walk_checkpoint) walk_checkpoint();
			if (stopping) break;
			errno = 0;
			auto *entry = fts_read(tree.get());
			if (!entry) {
				if (errno) {
					throw std::system_error(errno, std::generic_category(), "directory walk " + root);
				}
				break;
			}
			const size_t level = entry->fts_level;
			if (entry->fts_info == FTS_D) {
				scopes.resize(level);
				names.resize(level);
				const string path = entry->fts_path;
				auto scope = level ? scopes.back() : initial;
				const bool boundary = level && mounts.count(path);
				const bool skipped = level && skip_roots && skip_roots->count(path);
				if (boundary || skipped || within(path, state)) {
					fts_set(tree.get(), entry, FTS_SKIP);
					continue;
				}
				if (pace_dir && (++dir_step & 7) == 0) {
					pace_dir();
					if (stopping) {
						break;
					}
				}

				const Fd dir = open_path(path, O_RDONLY | O_DIRECTORY);
				struct stat st {};
				if (!readable_scope_directory(dir, st)) {
					fts_set(tree.get(), entry, FTS_SKIP);
					continue;
				}
				const auto previous = scope.repo;
				string original;
				if (level) {
					const auto candidate = names.back().originals.find(entry->fts_name);
					if (candidate != names.back().originals.end()) {
						original = candidate->second;
					}
				} else if (complete_roots && std::any_of(boundaries.begin(), boundaries.end(),
					[&](const auto &boundary) { return path != boundary && within(path, boundary); })) {
					original = original_backup(path, state, mounts);
				}
				DirectoryNames children;
				errno = 0;
				auto *child = fts_children(tree.get(), 0);
				if (!child && errno) {
					throw std::system_error(errno, std::generic_category(), "directory children " + path);
				}
				for (; child && !stopping; child = child->fts_link) {
					directory_name(children, dir, path, child->fts_name, state, mounts);
				}
				select_scope(path, dir, st, policy, scope, original, &children);
				if (scope.repo && (scope.repo != previous || !level)) {
					policy.observe_scope(scope.repo->path);
					found(*scope.repo);
				}
				scopes.push_back(std::move(scope));
				names.push_back(std::move(children));
			} else if ((entry->fts_info == FTS_F || entry->fts_info == FTS_NSOK) &&
				level && scopes.size() >= level) {
				auto repo = scopes[level - 1].repo;
				const auto original = names[level - 1].originals.find(entry->fts_name);
				const bool backup = backup_name(entry->fts_name);
				const bool independent = policy.file_scope(entry->fts_path);
				if (!repo && !backup && !independent && original == names[level - 1].originals.end()) {
					continue;
				}
				struct stat st {};
				if (!mounts.count(entry->fts_path) && lstat(entry->fts_path, &st) == 0 && S_ISREG(st.st_mode)) {
					if (st.st_nlink == 1 && (backup || independent || (!repo && original != names[level - 1].originals.end()))) {
						const Fd fd = open_path(entry->fts_path, O_RDONLY);
						repo = make_scope(entry->fts_path, fd, st, backup || independent ? string() : original->second);
						if (repo) {
							policy.observe_scope(repo->path);
							found(*repo);
						}
					}
					if (repo) {
						file(*repo, entry->fts_path, st);
					}
				}
			}
		}
	}
}

void check(int code, sqlite3 *db)
{
	if (code != SQLITE_OK) {
		throw std::runtime_error(db ? sqlite3_errmsg(db) : sqlite3_errstr(code));
	}
}

class Statement {
	std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> stmt {nullptr, sqlite3_finalize};
	sqlite3 *db;

public:
	Statement(sqlite3 *database, const char *sql) : db(database)
	{
		sqlite3_stmt *prepared = nullptr;
		check(sqlite3_prepare_v2(db, sql, -1, &prepared, nullptr), db);
		stmt.reset(prepared);
	}

	Statement &bind(int col, Integer value)
	{
		check(sqlite3_bind_int64(stmt.get(), col, value), db);
		return *this;
	}

	Statement &bind(int col, const string &value)
	{
		check(sqlite3_bind_blob(stmt.get(), col, value.data(), value.size(), SQLITE_TRANSIENT), db);
		return *this;
	}

	Integer number(int col) const { return sqlite3_column_int64(stmt.get(), col); }

	string bytes(int col) const
	{
		const auto *data = sqlite3_column_blob(stmt.get(), col);
		return data ? string(static_cast<const char *>(data), sqlite3_column_bytes(stmt.get(), col)) : string();
	}

	bool next()
	{
		const auto code = sqlite3_step(stmt.get());
		if (code == SQLITE_ROW) {
			return true;
		}
		if (code != SQLITE_DONE) {
			check(code, db);
		}
		return false;
	}

	void reset() { check(sqlite3_reset(stmt.get()), db); }

	void run()
	{
		next();
		reset();
	}
};

struct Stamp {
	// ctime detects same-size rewrites with a restored mtime and changes to permissions.
	std::array<Integer, 7> values;

	explicit Stamp(const struct stat &st) : values {
		static_cast<Integer>(st.st_dev), static_cast<Integer>(st.st_ino), st.st_size,
		st.st_mtim.tv_sec, st.st_mtim.tv_nsec, st.st_ctim.tv_sec, st.st_ctim.tv_nsec,
	} {}

	explicit Stamp(const Statement &row, int first)
	{
		for (size_t i = 0; i < values.size(); ++i) {
			values[i] = row.number(first + i);
		}
	}

	void bind(Statement &row, int first) const
	{
		for (size_t i = 0; i < values.size(); ++i) {
			row.bind(first + i, values[i]);
		}
	}
};

struct SourceCandidate {
	Integer id;
	string path, root, repo;
	Stamp stamp;
	Integer offset;

	explicit SourceCandidate(const Statement &row) :
		id(row.number(0)), path(row.bytes(1)), root(row.bytes(2)), repo(row.bytes(3)),
		stamp(row, 4), offset(row.number(11)) {}
};

class FirstSourceCache {
	using Key = std::tuple<Integer, Integer, string, string, string>;
	using Entries = std::map<Key, std::optional<SourceCandidate>, std::less<>>;
	// Keep only a small number of rows, including empty lookups. FIFO eviction
	// bounds memory without retaining source descriptors or qualification results.
	static constexpr size_t capacity = 64;
	Entries entries;
	std::array<Entries::iterator, capacity> order {};
	size_t next = 0;

public:
	const std::optional<SourceCandidate> &get(Statement &sources, Integer hash, Integer length,
		const string &fsid, const string &repo, const string &root, bool &query_started)
	{
		query_started = false;
		const auto found = entries.find(std::tie(hash, length, fsid, repo, root));
		if (found != entries.end()) {
			return found->second;
		}
		std::optional<SourceCandidate> first;
		sources.bind(1, hash).bind(2, length).bind(3, fsid).bind(4, repo).bind(5, root);
		if (sources.next()) {
			first.emplace(sources);
			// Preserve the live cursor for fallback on a miss, so a rejected
			// first row does not require executing this same query a second time.
			query_started = true;
		} else {
			sources.reset();
		}
		if (entries.size() == capacity) {
			entries.erase(order[next]);
		}
		const auto inserted = entries.emplace(Key {hash, length, fsid, repo, root}, std::move(first)).first;
		order[next] = inserted;
		next = (next + 1) % capacity;
		return inserted->second;
	}
};

bool current(int fd, const Stamp &stamp)
{
	struct stat st {};
	return fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_nlink == 1 &&
		Stamp(st).values == stamp.values;
}

bool current_managed_scope(const string &root, const string &boundary, const string &state,
	const ScanPolicy &policy, const Mounts &mounts, bool original_file = false)
{
	if (root == boundary || policy.observed_scope(root)) {
		return true;
	}
	if (policy.rejected_scope(root)) {
		return false;
	}
	// Old artifacts such as node_modules may now belong to their installation.
	// Replay only unvisited deeper roots; normal version roots need no extra IO.
	std::vector<string> ancestors;
	for (auto path = original_file ? fs::path(root).parent_path() : fs::path(root);; path = path.parent_path()) {
		ancestors.push_back(path.string());
		if (path.string() == boundary) {
			break;
		}
	}
	std::reverse(ancestors.begin(), ancestors.end());
	WalkScope scope;
	for (const auto &path : ancestors) {
		if (within(path, state) || (path != boundary && mounts.count(path))) {
			return false;
		}
		const Fd dir = open_path(path, O_RDONLY | O_DIRECTORY);
		struct stat st {};
		if (!readable_scope_directory(dir, st)) {
			return false;
		}
		const auto previous = scope.repo;
		select_scope(path, dir, st, policy, scope);
		if (path != boundary && scope.repo == previous && (!scope.repo || scope.storage)) {
			const auto original = original_backup(path, state, mounts);
			if (!original.empty()) {
				select_scope(path, dir, st, policy, scope, original);
			}
		}
	}
	const bool valid = original_file ? !scope.repo : scope.repo && scope.repo->path == root;
	if (!valid) {
		policy.reject_scope(root);
	}
	return valid;
}

Fd open_indexed(const string &path, const string &root, const string &repo, const Stamp &stamp,
	const ScanPolicy &policy, const string &state, const Mounts &mounts)
{
	if (!within(path, root) || within(path, state) || !policy.allowed_path(path)) {
		return {};
	}
	const auto boundary = policy.scope_boundary(path, mounts);
	// Partial scans can contain both old and new ownership records. Reject
	// an old ancestor without letting it source files in the same new scope.
	if (!boundary.empty() && root.size() < boundary.size()) {
		return {};
	}
	Fd dir = open_path(root, O_RDONLY);
	struct stat st {};
	const auto name = std::string_view(root).substr(root.find_last_of('/') + 1);
	const auto separator = repo.find(':');
	if (fstat(dir, &st) < 0 || identity(st) != repo.substr(0, separator)) {
		return {};
	}
	bool original = false;
	if (separator != string::npos) {
		const auto backup = repo.substr(separator + 1);
		const auto parent_path = fs::path(root).parent_path().string();
		const Fd parent = open_path(parent_path, O_RDONLY | O_DIRECTORY);
		original = qualified_backup_original(parent, parent_path, backup.c_str(), state, mounts) == name;
	}
	if (S_ISREG(st.st_mode)) {
		if (original && !backup_name(name) && !policy.file_scope(root) && !boundary.empty() &&
			!current_managed_scope(root, boundary, state, policy, mounts, true)) {
			return {};
		}
		return path == root && (backup_name(name) || original || policy.file_scope(root)) &&
			current(dir, stamp) && writable_btrfs(dir)
			? dir : Fd {};
	}
	if (!S_ISDIR(st.st_mode) || !readable_scope_directory(dir, st) || !within(path, root) || path == root ||
		(!original && !backup_name(name) && !backup_storage_scope(root) && !policy.storage_scope(root) &&
			policy.managed_scope(root) == ManagedScope::none && !git_repository(dir) && !policy.artifact_scope(root, dir, st))) {
		return {};
	}
	if (!boundary.empty() && !current_managed_scope(root, boundary, state, policy, mounts)) {
		return {};
	}

	// Open the member relative to the verified scope directory.
	Fd fd = open_path(path.substr(root == "/" ? 1 : root.size() + 1), O_RDONLY, dir);
	return current(fd, stamp) && writable_btrfs(fd) ? fd : Fd {};
}

using Extents = std::vector<crucible::FiemapExtent>;

Extents extent_map(int fd, uint64_t offset, uint64_t length)
{
	crucible::Fiemap map(offset, length);
	// Delayed or unknown allocations are excluded from the accounting.
	map.m_flags = 0;
	try {
		map.do_ioctl(fd);
	} catch (const std::system_error &) {
		return {};
	}
	return std::move(map.m_extents);
}

bool allocated(const crucible::FiemapExtent &extent)
{
	constexpr auto uncertain = FIEMAP_EXTENT_UNKNOWN | FIEMAP_EXTENT_DELALLOC |
		FIEMAP_EXTENT_UNWRITTEN | FIEMAP_EXTENT_DATA_INLINE;
	return extent.fe_physical && !(extent.fe_flags & uncertain);
}

using SharedMapping = std::vector<std::pair<uint64_t, uint64_t>>;

SharedMapping shared_mapping(const Extents &extents, uint64_t offset, uint64_t length)
{
	SharedMapping mapping;
	const auto end = offset + length;
	for (const auto &extent : extents) {
		const uint64_t extent_end = extent.fe_logical + extent.fe_length;
		if (extent_end <= offset) {
			continue;
		}
		// Btrfs reports the encoded extent's base without its decoded offset.
		// Only plain, fully mapped blocks prove that two ranges already share data.
		constexpr auto allowed = FIEMAP_EXTENT_SHARED | FIEMAP_EXTENT_LAST;
		if (extent.fe_logical > offset || !extent.fe_physical ||
			!(extent.fe_flags & FIEMAP_EXTENT_SHARED) || (extent.fe_flags & ~allowed)) {
			return {};
		}
		const auto physical = extent.fe_physical + (offset - extent.fe_logical);
		const auto span = std::min(end, extent_end) - offset;
		if (!mapping.empty() && mapping.back().first + mapping.back().second == physical) {
			mapping.back().second += span;
		} else {
			mapping.emplace_back(physical, span);
		}
		offset += span;
		if (offset == end) {
			return mapping;
		}
	}
	return {};
}

uint64_t newly_shared(const Extents &before, int fd, uint64_t offset, uint64_t length)
{
	if (!length || std::none_of(before.begin(), before.end(), [](const auto &extent) {
		return allocated(extent) && !(extent.fe_flags & FIEMAP_EXTENT_SHARED);
	})) {
		return 0;
	}

	const auto after = extent_map(fd, offset, length);
	uint64_t bytes = 0;
	size_t i = 0, j = 0;
	while (i < before.size() && j < after.size()) {
		const auto &old = before[i];
		const auto &now = after[j];
		const auto old_end = old.fe_logical + old.fe_length;
		const auto new_end = now.fe_logical + now.fe_length;
		if (allocated(old) && !(old.fe_flags & FIEMAP_EXTENT_SHARED) &&
			allocated(now) && (now.fe_flags & FIEMAP_EXTENT_SHARED)) {
			const auto start = std::max({offset, static_cast<uint64_t>(old.fe_logical),
				static_cast<uint64_t>(now.fe_logical)});
			const auto end = std::min({offset + length, static_cast<uint64_t>(old_end),
				static_cast<uint64_t>(new_end)});
			if (end > start) {
				bytes += end - start;
			}
		}
		if (old_end <= new_end) {
			++i;
		}
		if (new_end <= old_end) {
			++j;
		}
	}
	return bytes;
}

string json_utf8(std::string_view data)
{
	string result;
	result.reserve(data.size());
	for (size_t i = 0; i < data.size();) {
		const auto lead = static_cast<unsigned char>(data[i]);
		size_t length = lead < 0x80 ? 1 :
			lead >= 0xc2 && lead <= 0xdf ? 2 :
			lead >= 0xe0 && lead <= 0xef ? 3 :
			lead >= 0xf0 && lead <= 0xf4 ? 4 : 0;
		bool valid = length && length <= data.size() - i;
		for (size_t j = 1; valid && j < length; ++j) {
			const auto next = static_cast<unsigned char>(data[i + j]);
			valid = next >= 0x80 && next <= 0xbf;
			if (j == 1) {
				valid = valid && !(lead == 0xe0 && next < 0xa0) &&
					!(lead == 0xed && next >= 0xa0) &&
					!(lead == 0xf0 && next < 0x90) && !(lead == 0xf4 && next >= 0x90);
			}
		}
		if (valid) {
			result.append(data.data() + i, length);
			i += length;
		} else {
			// Linux paths are byte strings. Keep database keys exact and replace
			// invalid bytes only in the JSON text displayed by consumers.
			result += "\\ufffd";
			++i;
		}
	}
	return result;
}

Integer unix_time()
{
	return std::chrono::duration_cast<std::chrono::seconds>(
		std::chrono::system_clock::now().time_since_epoch()).count();
}

struct DedupEvent {
	Integer at;
	string source, destination;
	uint64_t bytes;
};

struct Activity {
	string phase = "stopped";
	string scan_kind = "full", scan_root;
	Integer phase_started_at = unix_time();
	Integer repositories = 0, scanned_files = 0, hashed_files = 0, indexed_chunks = 0;
	Integer processed_files = 0, matched_ranges = 0, already_shared_ranges = 0, rejected_ranges = 0;
	Integer io_backoff_seconds = 0;
	Integer next_scan_at = 0;
};

// Publish a complete snapshot so readers can open it during any index transaction.
size_t publish_stats(sqlite3 *sql, const string &state, const Activity &activity,
	const std::vector<DedupEvent> &events)
{
	// SQLite handles JSON escaping, including paths with quotes or newlines.
	Statement event_json(sql, "SELECT json_object('at',?,'source',CAST(? AS TEXT),"
		"'destination',CAST(? AS TEXT),'bytes',?)");
	string recent = "[";
	for (const auto &event : events) {
		if (recent.size() > 1) {
			recent += ',';
		}
		event_json.bind(1, event.at).bind(2, event.source).bind(3, event.destination)
			.bind(4, event.bytes).next();
		recent += event_json.bytes(0);
		event_json.reset();
	}
	recent += ']';
	Statement snapshot(sql, R"SQL(
		WITH credit(path, dest_bytes, source_bytes) AS (
			SELECT path, 0, 0 FROM repositories
			UNION ALL SELECT destination, bytes, 0 FROM dedup_totals
			UNION ALL SELECT source, 0, bytes FROM dedup_totals
		), projects AS (
			SELECT path, sum(dest_bytes) AS bytes, sum(source_bytes) AS source_bytes
			FROM credit GROUP BY path ORDER BY bytes DESC, path
		), pairs AS (
			SELECT min(source, destination) AS a, max(source, destination) AS b,
				sum(bytes) AS bytes, sum(CASE WHEN destination < source THEN bytes ELSE 0 END) AS to_a
			FROM dedup_totals GROUP BY a,b ORDER BY bytes DESC, a,b
		)
		SELECT json_object(
			'version', 1,
			'startedAt', (SELECT started_at FROM stats_epoch),
			'updatedAt', unixepoch(),
			'totalBytes', (SELECT coalesce(sum(bytes),0) FROM dedup_totals),
			'rangeCount', (SELECT coalesce(sum(ranges),0) FROM dedup_totals),
			'activity', json_object(
				'phase', CAST(? AS TEXT), 'phaseStartedAt', ?,
				'repositories', ?, 'scannedFiles', ?, 'hashedFiles', ?, 'indexedChunks', ?,
				'processedFiles', ?, 'matchedRanges', ?, 'alreadySharedRanges', ?,
				'rejectedRanges', ?, 'ioBackoffSeconds', ?, 'nextScanAt', ?,
				'scanKind', CAST(? AS TEXT), 'scanRoot', CAST(? AS TEXT)),
			'recentEvents', json(CAST(? AS TEXT)),
			'projects', json((SELECT json_group_array(json_object(
				'path', CAST(path AS TEXT), 'bytes', bytes, 'sourceBytes', source_bytes)) FROM projects)),
			'pairs', json((SELECT json_group_array(json_object(
				'a', CAST(a AS TEXT), 'b', CAST(b AS TEXT), 'bytes', bytes, 'toA', to_a)) FROM pairs))
		)
	)SQL");
	snapshot.bind(1, activity.phase).bind(2, activity.phase_started_at)
		.bind(3, activity.repositories).bind(4, activity.scanned_files)
		.bind(5, activity.hashed_files).bind(6, activity.indexed_chunks)
		.bind(7, activity.processed_files).bind(8, activity.matched_ranges)
		.bind(9, activity.already_shared_ranges).bind(10, activity.rejected_ranges)
		.bind(11, activity.io_backoff_seconds)
		.bind(12, activity.next_scan_at).bind(13, activity.scan_kind).bind(14, activity.scan_root)
		.bind(15, recent).next();
	auto data = json_utf8(snapshot.bytes(0));
	data.push_back('\n');
	string temp = state + "/.stats.XXXXXX";
	const Fd fd = mkstemp(temp.data());
	if (!fd) {
		throw std::system_error(errno, std::generic_category(), "create statistics snapshot");
	}
	try {
		crucible::write_or_die(fd, data);
		crucible::rename_or_die(temp, state + "/stats.json");
	} catch (...) {
		unlink(temp.c_str());
		throw;
	}
	return data.size();
}

// Limit periodic full-snapshot writes to about 256 KiB/s where possible.
// Phase changes and the last report of each pass always publish immediately.
constexpr std::chrono::seconds report_interval(size_t bytes)
{
	constexpr size_t rate = 256 * 1024;
	return std::chrono::seconds(std::clamp<size_t>(bytes / rate + (bytes % rate != 0), 10, 60));
}

class Index {
	Fd lock;
	std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db {nullptr, sqlite3_close};
	const string state;
	const ScanPolicy &policy;
	IoPacer &pacer;
	Activity activity;
	std::chrono::seconds report_period{10};
	bool auto_pause, auto_pause_io;
	PressurePause pressure, io_pressure;
	const string psi_path, io_psi_path;
	std::chrono::steady_clock::time_point next_control {};
	std::vector<DedupEvent> recent_events;

	void exec(const char *sql) { check(sqlite3_exec(db.get(), sql, nullptr, nullptr, nullptr), db.get()); }

	void publish()
	{
		activity.io_backoff_seconds = pacer.backoff_seconds();
		report_period = report_interval(publish_stats(db.get(), state, activity, recent_events));
	}

	void phase(const string &name, long delay = 0)
	{
		activity.phase = name;
		activity.phase_started_at = unix_time();
		activity.next_scan_at = delay ? activity.phase_started_at + delay : 0;
		publish();
	}

public:
	Index(const string &directory, const ScanPolicy &scan_policy, IoPacer &io_pacer, bool automatic = false, string psi = "/proc/pressure/memory",
		bool automatic_io = false, string io_psi = "/proc/pressure/io")
		: state(directory), policy(scan_policy), pacer(io_pacer), auto_pause(automatic), auto_pause_io(automatic_io),
		  psi_path(std::move(psi)), io_psi_path(std::move(io_psi))
	{
		{
			// A status command temporarily holds this lock when no daemon is
			// running. Serialize startup with its probe, but keep the genuine
			// duplicate-daemon test non-blocking and release the guard before
			// SQLite initialization or other potentially slow work.
			const auto guard = lock_scan_control(state);
			lock = open((state + "/lock").c_str(), O_CREAT | O_CLOEXEC | O_NOFOLLOW | O_RDWR, 0600);
			if (!lock || flock(lock, LOCK_EX | LOCK_NB) < 0) {
				throw std::runtime_error("cannot lock index (is project-bees already running?): " + state);
			}
		}
		sqlite3 *connection = nullptr;
		const int code = sqlite3_open_v2((state + "/index.sqlite3").c_str(), &connection,
			SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_NOFOLLOW, nullptr);
		db.reset(connection);
		check(code, db.get());
		check(sqlite3_busy_timeout(db.get(), 5000), db.get());
		exec("PRAGMA journal_mode = WAL; PRAGMA synchronous = NORMAL;"
			"PRAGMA cache_size = -8192; PRAGMA temp_store = FILE; PRAGMA foreign_keys = ON;"
			"CREATE TABLE IF NOT EXISTS files (id INTEGER PRIMARY KEY, path TEXT UNIQUE, root TEXT,"
			" repo TEXT, fsid TEXT, seen INTEGER, pending INTEGER, device INTEGER, inode INTEGER,"
			" size INTEGER, msec INTEGER, mnsec INTEGER, csec INTEGER, cnsec INTEGER);"
			"CREATE INDEX IF NOT EXISTS files_pending ON files (pending, id);"
			"CREATE TEMP TABLE scan_seen (id INTEGER PRIMARY KEY) WITHOUT ROWID;"
			"CREATE TABLE IF NOT EXISTS chunks (file INTEGER REFERENCES files(id) ON DELETE CASCADE,"
			" start INTEGER, length INTEGER, hash INTEGER, PRIMARY KEY(file, start)) WITHOUT ROWID;"
			"CREATE INDEX IF NOT EXISTS chunk_match ON chunks (hash, length, file);"
			"CREATE TABLE IF NOT EXISTS repositories (path BLOB PRIMARY KEY, seen INTEGER) WITHOUT ROWID;"
			"CREATE TABLE IF NOT EXISTS dedup_totals (source BLOB, destination BLOB,"
			" bytes INTEGER NOT NULL, ranges INTEGER NOT NULL, PRIMARY KEY(source,destination)) WITHOUT ROWID;"
			"CREATE TABLE IF NOT EXISTS stats_epoch (id INTEGER PRIMARY KEY, started_at INTEGER);"
			"INSERT OR IGNORE INTO stats_epoch VALUES (1, unixepoch());");
		publish();
	}

	void checkpoint()
	{
		auto now = std::chrono::steady_clock::now();
		if (now < next_control || stopping) return;
		bool paused;
		do {
			const auto guard = lock_scan_control(state);
			if (auto_pause && pressure.sample(std::chrono::duration<double>(now.time_since_epoch()).count(), read_pressure(psi_path)))
				control_marker(state + "/auto-pause");
			if (auto_pause_io && io_pressure.sample(std::chrono::duration<double>(now.time_since_epoch()).count(),
				read_pressure(io_psi_path, "full", "avg60")))
				control_marker(state + "/auto-pause-io");
			paused = fs::exists(state + "/pause") || fs::exists(state + "/auto-pause") || fs::exists(state + "/auto-pause-io");
			if (paused && !fs::exists(state + "/paused")) control_marker(state + "/paused");
			else if (!paused) fs::remove(state + "/paused");
			flock(guard, LOCK_UN);
			if (paused && !stopping) {
				std::this_thread::sleep_for(std::chrono::seconds(1));
				now = std::chrono::steady_clock::now();
			}
		} while (paused && !stopping);
		next_control = std::chrono::steady_clock::now() + std::chrono::seconds(1);
	}

	void scan(const std::vector<string> &roots, bool complete = true,
		const std::vector<string> *complete_roots = nullptr, const std::set<string> *skip_roots = nullptr)
	{
		policy.begin_scan();
		pacer.reset_stats();
		activity = Activity {};
		activity.scan_kind = complete ? "full" : "priority";
		activity.scan_root = !complete && roots.size() == 1 ? roots.front() : "";
		phase("scanning");
		auto *sql = db.get();
		// Keep scan membership temporary so unchanged files do not rewrite the index.
		exec("DELETE FROM scan_seen");
		// Repository epochs also work with an existing index; files.seen stays compatible.
		Statement latest(sql, "SELECT coalesce(max(seen),0) + 1 FROM repositories");
		latest.next();
		const auto round = latest.number(0);
		latest.reset();

		Statement existing(sql, "SELECT id,root,repo,fsid,device,inode,size,msec,mnsec,csec,cnsec"
			" FROM files WHERE path=?");
		Statement touch(sql, "INSERT OR IGNORE INTO scan_seen VALUES (?)");
		Statement change_owner(sql, "UPDATE files SET root=?,repo=?,pending=1 WHERE id=?");
		Statement remove(sql, "DELETE FROM files WHERE path=?");
		Statement finish_hash(sql, "UPDATE files SET cnsec=? WHERE id=?");
		Statement add(sql, "INSERT INTO files(path,root,repo,fsid,seen,pending,device,inode,size,msec,mnsec,csec,cnsec)"
			" VALUES(?,?,?,?,?,1,?,?,?,?,?,?,?)");
		Statement add_chunk(sql, "INSERT INTO chunks VALUES (?,?,?,?)");
		Statement add_repo(sql, "INSERT INTO repositories VALUES (?,?)"
			" ON CONFLICT(path) DO UPDATE SET seen=excluded.seen");

		std::array<char, chunk_size> buffer;
		const std::array<char, chunk_size> zeros {};
		size_t batch = 0;
		unsigned unchanged_batch = 0;
		bool in_tx = false;
		auto ensure_tx = [&]() {
			if (!in_tx) {
				exec("BEGIN");
				in_tx = true;
			}
		};
		auto release_tx = [&]() {
			if (in_tx) {
				exec("COMMIT");
				in_tx = false;
				batch = 0;
			}
		};
		auto yield_for_control = [&] {
			release_tx();
			checkpoint();
		};
		auto poll_control = [&] {
			if (std::chrono::steady_clock::now() >= next_control) yield_for_control();
		};
		auto next_report = std::chrono::steady_clock::now() + report_period;
		auto report_scan = [&]() {
			const auto now = std::chrono::steady_clock::now();
			if (now >= next_report) {
				release_tx();
				publish();
				std::cout << "scanning repositories=" << activity.repositories
					<< " scanned_files=" << activity.scanned_files
					<< " hashed_files=" << activity.hashed_files
					<< " indexed_chunks=" << activity.indexed_chunks
					<< " io_backoff_s=" << activity.io_backoff_seconds << std::endl;
				next_report = std::chrono::steady_clock::now() + report_period;
			}
		};
		auto pace_scan = [&]() {
			poll_control();
			pacer.pace_scan(yield_for_control);
			report_scan();
		};
		ensure_tx();
		walk(roots, state, policy, [&](const Repository &repo) {
			ensure_tx();
			add_repo.bind(1, repo.path).bind(2, round).run();
			++activity.repositories;
		},
			[&](const Repository &repo, const string &path, const struct stat &st) {
			if (st.st_nlink != 1 || !st.st_blocks || st.st_size < static_cast<off_t>(repo.sector_size)) {
				return;
			}
			if (stopping) {
				return;
			}
			ensure_tx();
			++activity.scanned_files;
			if (++batch == 128) {
				release_tx();
				ensure_tx();
			}
			const Stamp stamp(st);
			existing.bind(1, path);
			const bool indexed = existing.next();
			const auto previous_id = indexed ? existing.number(0) : 0;
			const bool same_content = indexed && existing.bytes(3) == repo.fsid &&
				stamp.values == Stamp(existing, 4).values;
			const bool unchanged = same_content && existing.bytes(1) == repo.path &&
				existing.bytes(2) == repo.key;
			if (unchanged) {
				touch.bind(1, previous_id).run();
			}
			existing.reset();
			if (unchanged) {
				// Metadata-only visits reuse the committed hash. Pace them in
				// small batches instead of charging one content-read slot each.
				if (++unchanged_batch == 8) {
					unchanged_batch = 0;
					pace_scan();
				}
				return;
			}

			pace_scan();
			if (stopping) {
				return;
			}
			ensure_tx();
			Fd fd = open_path(path, O_RDONLY);
			if (!current(fd, stamp)) {
				return;
			}
			if (same_content) {
				// Scope discovery may change an unchanged file's owner. Its
				// committed chunk index is still valid, but the new scope must
				// participate in pending wake-up and candidate selection.
				change_owner.bind(1, repo.path).bind(2, repo.key).bind(3, previous_id).run();
				touch.bind(1, previous_id).run();
				return;
			}
			remove.bind(1, path).run();
			add.bind(1, path).bind(2, repo.path).bind(3, repo.key).bind(4, repo.fsid).bind(5, round);
			stamp.bind(add, 6);
			// A rate-limit wait or pause can commit part of a large file. A
			// negative nanosecond stamp forces a rescan after an abrupt exit.
			add.bind(12, -1).run();
			const auto id = sqlite3_last_insert_rowid(sql);
			bool complete = true;
			// Let the kernel reclaim streamed data under pressure. Forcing
			// eviction here makes Btrfs reread it during byte comparison.
			if (st.st_size >= static_cast<off_t>(chunk_size)) {
				(void)posix_fadvise(fd, 0, 0, POSIX_FADV_NOREUSE);
			}
			off_t data_end = 0;
			for (off_t offset = 0; offset < st.st_size;) {
				if (offset >= data_end) {
					// Discover each data run once. Round the start down so a
					// chunk containing both data and a hole keeps its old hash.
					const auto data = lseek(fd, offset, SEEK_DATA);
					if (data < 0 && errno == ENXIO) {
						break;
					}
					if (data >= offset && data < st.st_size) {
						if (data == offset && st.st_size - offset > static_cast<off_t>(chunk_size)) {
							data_end = lseek(fd, data, SEEK_HOLE);
						}
						offset = data - data % chunk_size;
					}
				}
				const auto len = std::min<off_t>(chunk_size, st.st_size - offset);
				if (len < static_cast<off_t>(repo.sector_size)) {
					break;
				}
				// Charge every 128 KiB read, not just every sixteen chunks.
				pace_scan();
				if (stopping || pread(fd, buffer.data(), len, offset) != len) {
					complete = false;
					break;
				}
				if (std::memcmp(buffer.data(), zeros.data(), len)) {
					ensure_tx();
					const auto hash = CityHash64(buffer.data(), len);
					add_chunk.bind(1, id).bind(2, offset).bind(3, len).bind(4, hash).run();
					++activity.indexed_chunks;
				}
				offset += len;
				report_scan();
			}
			ensure_tx();
			if (!complete || !current(fd, stamp)) {
				remove.bind(1, path).run();
			} else {
				finish_hash.bind(1, stamp.values.back()).bind(2, id).run();
				touch.bind(1, id).run();
				++activity.hashed_files;
			}
		}, complete_roots, skip_roots, pace_scan, poll_control);
		// An interrupted walk has an incomplete membership set and must not prune.
		ensure_tx();
		if (complete && !stopping) {
			Statement prune(sql, "DELETE FROM files WHERE id IN ("
				" SELECT id FROM files INDEXED BY files_pending"
				" WHERE id NOT IN (SELECT id FROM scan_seen))");
			prune.run();
			Statement prune_repositories(sql, "DELETE FROM repositories WHERE seen<>?");
			prune_repositories.bind(1, round).run();
		}
		release_tx();
		publish();
		std::cout << "scan repositories=" << activity.repositories << " hashed_files=" << activity.hashed_files
			<< " indexed_chunks=" << activity.indexed_chunks
			<< " io_backoff_s=" << activity.io_backoff_seconds
			<< (stopping ? " interrupted" : "") << std::endl;
	}

	void dedup(bool partial = false)
	{
		phase("deduplicating");
		const auto mounts = read_mounts();
		auto *sql = db.get();
		Statement has_existing(sql, "SELECT 1 FROM files WHERE pending=0 LIMIT 1");
		const bool have_existing = has_existing.next();
		has_existing.reset();
		if (have_existing) {
			// Snapshot each new content key once. The repository bounds tell us
			// whether any new copy belongs to a different repository.
			// CROSS JOIN keeps this incremental lookup driven by the new keys.
			const string fresh_input = partial ?
				"scan_seen picked CROSS JOIN files f INDEXED BY files_pending ON f.id=picked.id"
				" CROSS JOIN chunks added ON added.file=f.id" :
				"files f JOIN chunks added ON added.file=f.id";
			const string wake = R"SQL(
				WITH fresh AS MATERIALIZED (
					SELECT added.hash, added.length, f.fsid,
						min(f.repo) AS first_repo, max(f.repo) AS last_repo,
						min(f.root) AS first_root, max(f.root) AS last_root
					FROM )SQL" + fresh_input + R"SQL(
					WHERE f.pending=1 GROUP BY added.hash, added.length, f.fsid
				)
				UPDATE files SET pending=1 WHERE id IN (
					SELECT old.id FROM fresh
					CROSS JOIN chunks match ON match.hash=fresh.hash AND match.length=fresh.length
					CROSS JOIN files old ON old.id=match.file
					WHERE old.pending=0 AND old.fsid=fresh.fsid
						AND (old.repo<>fresh.first_repo OR old.repo<>fresh.last_repo)
						AND (old.root<>fresh.first_root OR old.root<>fresh.last_root)
				)
			)SQL";
			exec(wake.c_str());
		}
		Statement pending(sql, partial ?
			"SELECT f.id,f.path,f.root,f.repo,f.fsid,f.device,f.inode,f.size,f.msec,f.mnsec,f.csec,f.cnsec"
			" FROM scan_seen picked CROSS JOIN files f INDEXED BY files_pending ON f.id=picked.id"
			" WHERE picked.id>? AND f.pending=1 ORDER BY picked.id LIMIT 1" :
			"SELECT id,path,root,repo,fsid,device,inode,size,msec,mnsec,csec,cnsec"
			" FROM files WHERE pending=1 AND id>? ORDER BY id LIMIT 1");
		Statement chunks(sql, "SELECT start,length,hash FROM chunks WHERE file=?");
		// A paired root can retain different witness keys during a partial scan;
		// its files still belong to one scope and must never source each other.
		Statement sources(sql, "SELECT f.id,f.path,f.root,f.repo,f.device,f.inode,f.size,"
			" f.msec,f.mnsec,f.csec,f.cnsec,c.start FROM chunks c JOIN files f ON f.id=c.file"
			" WHERE c.hash=? AND c.length=? AND f.fsid=? AND f.repo<>? AND f.root<>? ORDER BY c.file,c.start");
		Statement consecutive(sql, R"SQL(
			SELECT d.start, d.length, s.hash=d.hash AND s.length=d.length AND NOT EXISTS (
				SELECT 1 FROM chunks earlier JOIN files f ON f.id=earlier.file
				WHERE earlier.hash=d.hash AND earlier.length=d.length AND earlier.file<=s.file
					AND (earlier.file<s.file OR earlier.start<s.start) AND f.fsid=?7 AND f.repo<>?8 AND f.root<>?9
			)
			FROM chunks d LEFT JOIN chunks s ON s.file=?1 AND s.start=?2+(d.start-?3)
			WHERE d.file=?4 AND d.start>=?5 AND d.start<?6 ORDER BY d.start
		)SQL");
		Statement done(sql, "UPDATE files SET pending=0 WHERE id=?");
		Statement record(sql, "INSERT INTO dedup_totals VALUES (?,?,?,1)"
			" ON CONFLICT(source,destination) DO UPDATE SET bytes=bytes+excluded.bytes, ranges=ranges+1");
		// This pass changes only pending flags and statistics. Indexed content,
		// paths and stamps remain fixed until the next scan, so the raw first row
		// is reusable; existing descriptor validation and kernel comparison remain unchanged.
		FirstSourceCache first_sources;

		Integer id = 0;
		uint64_t bytes = 0, shared = 0;
		int last_error = 0;
		unsigned batch = 0;
		bool in_tx = false;
		auto ensure_tx = [&]() {
			if (!in_tx) {
				exec("BEGIN");
				in_tx = true;
			}
		};
		auto release_tx = [&]() {
			if (in_tx) {
				exec("COMMIT");
				in_tx = false;
				batch = 0;
			}
		};
		auto yield_for_control = [&] {
			release_tx();
			checkpoint();
		};
		auto poll_control = [&] {
			if (std::chrono::steady_clock::now() >= next_control) yield_for_control();
		};
		auto next_report = std::chrono::steady_clock::now() + report_period;
		ensure_tx();
		while (!stopping && pending.bind(1, id).next()) {
			id = pending.number(0);
			const auto root = pending.bytes(2);
			const auto repo = pending.bytes(3);
			const auto fsid = pending.bytes(4);
			const Stamp dest_stamp(pending, 5);
			const auto destination_path = pending.bytes(1);
			const Fd dest = open_indexed(destination_path, root, repo, dest_stamp, policy, state, mounts);
			pending.reset();
			bool retry = false;
			if (static_cast<int>(dest) >= 0) {
				chunks.bind(1, id);
				Fd source;
				Integer source_id = 0;
				Integer completed_until = 0;
				while (!stopping && chunks.next()) {
					poll_control();
					if (stopping) break;
					const auto offset = chunks.number(0);
					const auto length = chunks.number(1);
					if (offset + length <= completed_until) {
						continue;
					}
					const auto hash = chunks.number(2);
					bool query_started = false;
					const auto &first = first_sources.get(sources, hash, length, fsid, repo, root, query_started);
					std::optional<SourceCandidate> fallback;
					auto next_candidate = [&]() -> const SourceCandidate * {
						if (!query_started) {
							sources.bind(1, hash).bind(2, length).bind(3, fsid).bind(4, repo).bind(5, root);
							query_started = true;
						}
						while (sources.next()) {
							// Resume the original order after the already attempted first
							// row, including further offsets in that same source file.
							if (sources.number(0) == first->id && sources.number(11) == first->offset) {
								continue;
							}
							fallback.emplace(sources);
							return &*fallback;
						}
						return nullptr;
					};
					for (const auto *candidate = first ? &*first : nullptr; !stopping && candidate;
						candidate = next_candidate()) {
						if (source_id != candidate->id) {
							source_id = candidate->id;
							source = open_indexed(candidate->path, candidate->root,
								candidate->repo, candidate->stamp, policy, state, mounts);
						}
						if (!source) {
							continue;
						}
						const auto source_offset = candidate->offset;
						const auto limit = std::min(max_dedup_size, dest_stamp.values[2] - offset);
						auto requested = length;
						if (length == static_cast<Integer>(chunk_size) && length < limit) {
							// Keep the first source for every chunk, including repeated
							// content within a file, so batching preserves space savings.
							consecutive.bind(1, source_id).bind(2, source_offset).bind(3, offset)
								.bind(4, id).bind(5, offset + length).bind(6, offset + limit)
								.bind(7, fsid).bind(8, repo).bind(9, root);
							while (consecutive.next()) {
								if (!consecutive.number(2) || consecutive.number(0) != offset + requested ||
									consecutive.number(1) > limit - requested) {
									break;
								}
								requested += consecutive.number(1);
							}
							consecutive.reset();
						}
						pacer.pace_dedup(yield_for_control);
						if (stopping) {
							break;
						}
						const auto before = extent_map(dest, offset, requested);
						const auto dest_mapping = shared_mapping(before, offset, requested);
						if (!dest_mapping.empty() && dest_mapping ==
							shared_mapping(extent_map(source, source_offset, requested), source_offset, requested)) {
							++activity.already_shared_ranges;
							++activity.matched_ranges;
							completed_until = offset + requested;
							break;
						}
						int status = 0;
						uint64_t accepted = 0;
						for (;;) {
							crucible::BtrfsExtentSame same(source, source_offset, requested);
							same.add(dest, offset);
							try {
								same.do_ioctl();
								status = same.m_info.front().status;
								accepted = same.m_info.front().bytes_deduped;
							} catch (const std::system_error &error) {
								status = -error.code().value();
							}
							if (status == 0) {
								break;
							}
							++activity.rejected_ranges;
							last_error = status;
							if (status == -ENOSPC || status == -ENOMEM || status == -EAGAIN || status == -EINTR) {
								retry = true;
								break;
							}
							if (requested == length || stopping) {
								break;
							}
							// A mismatch near the end can leave a large valid prefix.
							// Keep retries chunk-aligned and fall straight back for other errors.
							requested = status == BTRFS_SAME_DATA_DIFFERS
								? std::max(length, (requested / (2 * static_cast<Integer>(chunk_size))) *
									static_cast<Integer>(chunk_size))
								: length;
							pacer.pace_dedup(yield_for_control);
							if (stopping) {
								break;
							}
						}
						if (retry) {
							break;
						}
						if (status == 0) {
							const auto added = newly_shared(before, dest, offset, accepted);
							if (added && current(dest, dest_stamp)) {
								ensure_tx();
								record.bind(1, candidate->root).bind(2, root).bind(3, added).run();
								shared += added;
								const auto &source_path = candidate->path;
								if (!recent_events.empty() && recent_events.back().source == source_path &&
									recent_events.back().destination == destination_path) {
									recent_events.back().at = unix_time();
									recent_events.back().bytes += added;
								} else {
									if (recent_events.size() == 32) {
										recent_events.erase(recent_events.begin());
									}
									recent_events.push_back({unix_time(), source_path, destination_path, added});
								}
							}
							bytes += accepted;
							++activity.matched_ranges;
							completed_until = offset + accepted;
							retry = accepted < static_cast<uint64_t>(length);
							break;
						}
					}
					sources.reset();
					if (retry) {
						break;
					}
				}
				chunks.reset();
			}
			if (!retry && !stopping) {
				ensure_tx();
				done.bind(1, id).run();
			}
			if (!stopping) {
				++activity.processed_files;
			}
			poll_control();
			const auto now = std::chrono::steady_clock::now();
			if (++batch == 128 || now >= next_report) {
				release_tx();
				if (now >= next_report) {
					publish();
					std::cout << "deduplicating processed_files=" << activity.processed_files
						<< " matched_ranges=" << activity.matched_ranges
						<< " newly_shared_bytes=" << shared
						<< " already_shared_ranges=" << activity.already_shared_ranges
						<< " io_backoff_s=" << activity.io_backoff_seconds << std::endl;
					next_report = std::chrono::steady_clock::now() + report_period;
				}
				ensure_tx();
			}
		}
		pending.reset();
		release_tx();
		publish();
		std::cout << "dedup ranges=" << activity.matched_ranges << " kernel_bytes=" << bytes
			<< " newly_shared_bytes=" << shared
			<< " rejected=" << activity.rejected_ranges << " last_status=" << last_error
			<< " already_shared_ranges=" << activity.already_shared_ranges
			<< " io_backoff_s=" << activity.io_backoff_seconds
			<< (stopping ? " interrupted" : "") << std::endl;
	}

	void idle(long interval) { phase("idle", interval); }

	void finish() { fs::remove(state + "/paused"); phase("stopped"); }
};

string state_directory()
{
	const auto *state = std::getenv("XDG_STATE_HOME");
	if (state && *state == '/') {
		return string(state) + "/project-bees";
	}
	const auto *home = std::getenv("HOME");
	if (!home || !*home) {
		throw std::runtime_error("set HOME, XDG_STATE_HOME or --state-dir");
	}
	return string(home) + "/.local/state/project-bees";
}

string format_bytes(Integer bytes)
{
	static constexpr const char *units[] = {"B", "KiB", "MiB", "GiB", "TiB", "PiB"};
	double value = bytes > 0 ? static_cast<double>(bytes) : 0.0;
	size_t unit = 0;
	while (value >= 1024.0 && unit + 1 < std::size(units)) {
		value /= 1024.0;
		++unit;
	}
	std::ostringstream out;
	if (unit == 0) {
		out << static_cast<Integer>(value) << ' ' << units[unit];
	} else {
		out << std::fixed << std::setprecision(value < 10.0 ? 2 : 1) << value << ' ' << units[unit];
	}
	return out.str();
}

string shorten_home(const string &path)
{
	const auto *home = std::getenv("HOME");
	if (home && *home == '/') {
		const std::string_view prefix(home);
		if (path == prefix) {
			return "~";
		}
		if (path.size() > prefix.size() && path.compare(0, prefix.size(), prefix) == 0 && path[prefix.size()] == '/') {
			return "~" + path.substr(prefix.size());
		}
	}
	return path;
}

void print_summary(const string &stats_path)
{
	std::ifstream report(stats_path);
	if (!report) {
		throw std::runtime_error("statistics unavailable; run project-bees to initialize this state directory");
	}
	std::ostringstream buffer;
	buffer << report.rdbuf();
	const string raw = buffer.str();

	sqlite3 *connection = nullptr;
	std::unique_ptr<sqlite3, decltype(&sqlite3_close)> mem(nullptr, sqlite3_close);
	check(sqlite3_open(":memory:", &connection), connection);
	mem.reset(connection);

	Statement top(mem.get(), R"SQL(
		SELECT
			coalesce(json_extract(?1, '$.totalBytes'), 0),
			coalesce(json_extract(?1, '$.rangeCount'), 0),
			coalesce(json_extract(?1, '$.updatedAt'), 0),
			coalesce(json_extract(?1, '$.activity.phase'), 'unknown'),
			coalesce(json_extract(?1, '$.activity.scanKind'), ''),
			coalesce(json_extract(?1, '$.activity.scanRoot'), ''),
			coalesce(json_extract(?1, '$.activity.repositories'), 0),
			coalesce(json_extract(?1, '$.activity.scannedFiles'), 0),
			coalesce(json_extract(?1, '$.activity.hashedFiles'), 0),
			coalesce(json_extract(?1, '$.activity.indexedChunks'), 0),
			coalesce(json_extract(?1, '$.activity.processedFiles'), 0),
			coalesce(json_extract(?1, '$.activity.matchedRanges'), 0),
			coalesce(json_extract(?1, '$.activity.alreadySharedRanges'), 0),
			coalesce(json_extract(?1, '$.activity.rejectedRanges'), 0),
			coalesce(json_extract(?1, '$.activity.ioBackoffSeconds'), 0),
			coalesce(json_extract(?1, '$.activity.nextScanAt'), 0)
	)SQL");
	top.bind(1, raw);
	if (!top.next()) {
		throw std::runtime_error("cannot parse statistics snapshot");
	}
	const auto total_bytes = top.number(0);
	const auto range_count = top.number(1);
	const auto phase_name = top.bytes(3);
	const auto scan_kind = top.bytes(4);
	const auto scan_root = top.bytes(5);
	const auto repositories = top.number(6);
	const auto scanned_files = top.number(7);
	const auto hashed_files = top.number(8);
	const auto indexed_chunks = top.number(9);
	const auto processed_files = top.number(10);
	const auto matched_ranges = top.number(11);
	const auto already_shared = top.number(12);
	const auto rejected_ranges = top.number(13);
	const auto io_backoff = top.number(14);
	const auto next_scan_at = top.number(15);
	top.reset();

	std::cout << "Project Bees Summary\n";
	std::cout << "  Status:        " << phase_name;
	if (!scan_kind.empty() && (phase_name == "scanning" || phase_name == "deduplicating")) {
		std::cout << " (" << scan_kind;
		if (!scan_root.empty()) {
			std::cout << ": " << shorten_home(scan_root);
		}
		std::cout << ')';
	} else if (phase_name == "idle" && next_scan_at > 0) {
		const auto remaining = std::max<Integer>(0, next_scan_at - unix_time());
		std::cout << " (next scan in " << remaining << "s)";
	}
	std::cout << '\n';
	std::cout << "  Newly shared:  " << format_bytes(total_bytes) << " (" << range_count << " ranges)\n";
	std::cout << "  Pass activity: scopes=" << repositories
		<< " scanned=" << scanned_files
		<< " hashed=" << hashed_files
		<< " chunks=" << indexed_chunks
		<< " processed=" << processed_files
		<< " matched=" << matched_ranges
		<< " already_shared=" << already_shared
		<< " rejected=" << rejected_ranges
		<< " io_backoff=" << io_backoff << "s\n";

	Statement projects(mem.get(), R"SQL(
		SELECT json_extract(value, '$.path'), coalesce(json_extract(value, '$.bytes'), 0),
			coalesce(json_extract(value, '$.sourceBytes'), 0)
		FROM json_each(?1, '$.projects')
		WHERE coalesce(json_extract(value, '$.bytes'), 0) > 0
			OR coalesce(json_extract(value, '$.sourceBytes'), 0) > 0
		LIMIT 10
	)SQL");
	projects.bind(1, raw);
	bool any_projects = false;
	for (unsigned idx = 1; projects.next(); ++idx) {
		if (!any_projects) {
			std::cout << "\nTop scopes:\n";
			any_projects = true;
		}
		std::cout << "  " << idx << ". " << format_bytes(projects.number(1))
			<< "  " << shorten_home(projects.bytes(0));
		if (projects.number(2) > 0) {
			std::cout << "  (source: " << format_bytes(projects.number(2)) << ')';
		}
		std::cout << '\n';
	}
	projects.reset();

	Statement pairs(mem.get(), R"SQL(
		SELECT json_extract(value, '$.a'), json_extract(value, '$.b'),
			coalesce(json_extract(value, '$.bytes'), 0)
		FROM json_each(?1, '$.pairs')
		LIMIT 10
	)SQL");
	pairs.bind(1, raw);
	bool any_pairs = false;
	for (unsigned idx = 1; pairs.next(); ++idx) {
		if (!any_pairs) {
			std::cout << "\nTop scope pairs:\n";
			any_pairs = true;
		}
		std::cout << "  " << idx << ". " << format_bytes(pairs.number(2))
			<< "  " << shorten_home(pairs.bytes(0)) << " <-> " << shorten_home(pairs.bytes(1)) << '\n';
	}
	pairs.reset();

	Statement recent(mem.get(), R"SQL(
		SELECT json_extract(value, '$.source'), json_extract(value, '$.destination'),
			coalesce(json_extract(value, '$.bytes'), 0)
		FROM json_each(?1, '$.recentEvents')
		ORDER BY key DESC
		LIMIT 5
	)SQL");
	recent.bind(1, raw);
	bool any_recent = false;
	while (recent.next()) {
		if (!any_recent) {
			std::cout << "\nRecent sharing events:\n";
			any_recent = true;
		}
		std::cout << "  - " << format_bytes(recent.number(2))
			<< "  " << shorten_home(recent.bytes(0)) << " -> " << shorten_home(recent.bytes(1)) << '\n';
	}
	recent.reset();
}

} // namespace

int main(int argc, char **argv)
try {
	std::vector<string> roots, priority_roots;
	string state;
	bool once = false, discover = false, stats = false, summary = false;
	long interval = 300;
	std::optional<double> psi_limit;
	std::optional<unsigned> max_dedup_ops;
	std::optional<unsigned> max_scan_ops;
	enum { opt_summary = 1010, opt_psi_limit, opt_max_dedup_ops, opt_max_scan_ops };
	int control_action = 0;
	bool automatic = false, automatic_io = false;
	const option options[] = {
		{"root", required_argument, nullptr, 'r'},
		{"priority-root", required_argument, nullptr, 'p'},
		{"state-dir", required_argument, nullptr, 's'},
		{"interval", required_argument, nullptr, 'i'},
		{"once", no_argument, nullptr, '1'},
		{"discover", no_argument, nullptr, 'd'},
		{"stats", no_argument, nullptr, 't'},
		{"summary", no_argument, nullptr, opt_summary},
		{"psi-limit", required_argument, nullptr, opt_psi_limit},
		{"max-dedup-ops", required_argument, nullptr, opt_max_dedup_ops},
		{"max-scan-ops", required_argument, nullptr, opt_max_scan_ops},
		{"pause", no_argument, nullptr, 1000},
		{"resume", no_argument, nullptr, 1001},
		{"status", no_argument, nullptr, 1002},
		{"auto-pause", no_argument, nullptr, 1003},
		{"auto-pause-memory", no_argument, nullptr, 1003},
		{"auto-pause-io", no_argument, nullptr, 1004},
		{"help", no_argument, nullptr, 'h'},
		{nullptr, 0, nullptr, 0},
	};
	for (int opt; (opt = getopt_long(argc, argv, "r:p:s:i:1dth", options, nullptr)) != -1;) {
		switch (opt) {
		case 'r':
			roots.push_back(fs::canonical(optarg).string());
			if (!fs::is_directory(roots.back())) {
				throw std::runtime_error("--root expects a directory");
			}
			break;
		case 'p':
			priority_roots.push_back(fs::canonical(optarg).string());
			if (!fs::is_directory(priority_roots.back())) {
				throw std::runtime_error("--priority-root expects a directory");
			}
			break;
		case 's': state = optarg; break;
		case 'i': {
			char *end = nullptr;
			interval = std::strtol(optarg, &end, 10);
			if (end == optarg || *end || interval < 1 || interval > 86400) {
				throw std::runtime_error("--interval expects 1 to 86400 seconds");
			}
			break;
		}
		case '1': once = true; break;
		case 'd': discover = true; break;
		case 't': stats = true; break;
		case opt_summary: summary = true; break;
		case opt_psi_limit: {
			char *end = nullptr;
			const double value = std::strtod(optarg, &end);
			if (end == optarg || *end || !std::isfinite(value) || value < 0.0 || value > 100.0) {
				throw std::runtime_error("--psi-limit expects 0 to 100");
			}
			psi_limit = value;
			break;
		}
		case opt_max_dedup_ops: {
			char *end = nullptr;
			const long value = std::strtol(optarg, &end, 10);
			if (end == optarg || *end || value < 0 || value > 100000) {
				throw std::runtime_error("--max-dedup-ops expects 0 to 100000");
			}
			max_dedup_ops = static_cast<unsigned>(value);
			break;
		}
		case opt_max_scan_ops: {
			char *end = nullptr;
			const long value = std::strtol(optarg, &end, 10);
			if (end == optarg || *end || value < 0 || value > 100000) {
				throw std::runtime_error("--max-scan-ops expects 0 to 100000");
			}
			max_scan_ops = static_cast<unsigned>(value);
			break;
		}
		case 1000: case 1001: case 1002:
			if (control_action) throw std::runtime_error("choose one control action");
			control_action = opt; break;
		case 1003: automatic = true; break;
		case 1004: automatic_io = true; break;
		case 'h':
			std::cout << "Usage: project-bees [--root DIR]... [--state-dir DIR]\n"
				"                    [--priority-root DIR]...\n"
				"                    [--interval SECONDS] [--psi-limit PERCENT]\n"
				"                    [--max-dedup-ops OPS] [--max-scan-ops OPS]\n"
				"                    [--once | --discover | --stats | --summary]\n"
				"Discover Git/README projects, build/dependency directories, and named backups on mounted\n"
				"writable Btrfs filesystems and deduplicate ranges across scopes.\n"
				"Default system scans prioritize build caches, backups, opt applications, and user data.\n"
				"--priority-root adds an early directory pass within any --root limit.\n"
				"The default interval is 300 seconds after each pass.\n"
				"--pause / --resume / --status control the same --state-dir.\n"
				"--auto-pause / --auto-pause-memory enables memory PSI pauses (default off).\n"
				"--auto-pause-io independently enables I/O full avg60 PSI pauses (default off).\n"
				"Daemon mode paces random I/O (defaults: --psi-limit 5 --max-dedup-ops 20 --max-scan-ops 200);\n"
				"pass 0 to disable a limit. --once runs unthrottled unless limits are specified.\n"
				"--stats prints the daemon's cumulative statistics as JSON.\n"
				"--summary prints a human-readable summary of the latest statistics snapshot.\n";
			return 0;
		default: return 2;
		}
	}
	if (optind != argc || once + discover + stats + summary + bool(control_action) > 1) {
		throw std::runtime_error("invalid arguments; see --help");
	}
	std::signal(SIGINT, stop);
	std::signal(SIGTERM, stop);
	umask(0077);
	state = fs::weakly_canonical(fs::absolute(state.empty() ? state_directory() : state)).string();
	if (control_action) {
		fs::create_directories(state);
		const auto guard = lock_scan_control(state);
		if (control_action == 1000) control_marker(state + "/pause");
		if (control_action == 1001) { fs::remove(state + "/pause"); fs::remove(state + "/auto-pause"); fs::remove(state + "/auto-pause-io"); }
		Fd daemon = open((state + "/lock").c_str(), O_CLOEXEC | O_NOFOLLOW | O_RDWR);
		bool running = daemon && flock(daemon, LOCK_EX | LOCK_NB) < 0 && errno == EWOULDBLOCK;
		std::cout << "running=" << running << " requested=" << (fs::exists(state + "/pause") || fs::exists(state + "/auto-pause") || fs::exists(state + "/auto-pause-io"))
			<< " paused=" << (running && fs::exists(state + "/paused"))
			<< " manual=" << fs::exists(state + "/pause") << " automatic=" << (fs::exists(state + "/auto-pause") || fs::exists(state + "/auto-pause-io"))
			<< " automatic_memory=" << fs::exists(state + "/auto-pause")
			<< " automatic_io=" << fs::exists(state + "/auto-pause-io") << std::endl;
		return 0;
	}
	if (stats) {
		std::ifstream report(state + "/stats.json");
		if (!report) {
			throw std::runtime_error("statistics unavailable; run project-bees to initialize this state directory");
		}
		std::cout << report.rdbuf();
		return std::cout ? 0 : 1;
	}
	if (summary) {
		print_summary(state + "/stats.json");
		return std::cout ? 0 : 1;
	}
	const ScanPolicy policy(priority_roots, roots);
	if (discover) {
		walk(roots, state, policy, [](const Repository &repo) { std::cout << repo.path << '\n'; },
			[](const Repository &, const string &, const struct stat &) {});
		return 0;
	}
	IoBudget budget;
	budget.psi_limit = psi_limit.value_or(once ? 0.0 : 5.0);
	budget.max_dedup_ops = max_dedup_ops.value_or(once ? 0u : 20u);
	budget.max_scan_ops = max_scan_ops.value_or(once ? 0u : 200u);
	IoPacer pacer(budget);

	fs::create_directories(state);
	Index index(state, policy, pacer, automatic, "/proc/pressure/memory", automatic_io);
	fs::remove(state + "/paused");
	if (automatic && !read_pressure("/proc/pressure/memory"))
		std::cerr << "project-bees: memory PSI unavailable; manual pause remains available\n";
	if (automatic_io && !read_pressure("/proc/pressure/io", "full", "avg60"))
		std::cerr << "project-bees: I/O PSI unavailable; memory and manual controls remain independent\n";
	std::cout << "project-bees running, scan interval=" << interval << "s"
		<< " psi_limit=" << budget.psi_limit << "%"
		<< " max_dedup_ops=" << budget.max_dedup_ops
		<< " max_scan_ops=" << budget.max_scan_ops << std::endl;
	while (!stopping) {
		index.checkpoint();
		if (stopping) break;
		std::set<string> completed_priority;
		for (const auto &path : policy.priority_roots(roots)) {
			// Explicitly limited scans keep their original single-pass behavior
			// unless the caller requests an early pass as well.
			if (!roots.empty() && std::find(priority_roots.begin(), priority_roots.end(), path) == priority_roots.end()) {
				continue;
			}
			if (stopping) {
				break;
			}
			std::cout << "priority scan root=" << path << std::endl;
			index.scan({path}, false, &roots, &completed_priority);
			if (!stopping) {
				index.dedup(true);
				completed_priority.insert(path);
			}
		}
		if (stopping) {
			break;
		}
		std::cout << "full scan" << std::endl;
		index.scan(roots);
		if (!stopping) {
			index.dedup();
		}
		if (once || stopping) {
			break;
		}
		index.idle(interval);
		for (long seconds = 0; seconds < interval && !stopping; ++seconds) {
			index.checkpoint();
			std::this_thread::sleep_for(std::chrono::seconds(1));
		}
	}
	index.finish();
	return 0;
} catch (const std::exception &error) {
	std::cerr << "project-bees: " << error.what() << '\n';
	return 1;
}
