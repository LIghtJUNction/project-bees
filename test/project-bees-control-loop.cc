// Exercise the production controller with a PSI fixture; never traverse mounts.
#define main project_bees_cli_main
#include "../src/project-bees.cc"
#undef main
static_assert(report_interval(0).count() == 10);
static_assert(report_interval(2560 * 1024).count() == 10);
static_assert(report_interval(2560 * 1024 + 1).count() == 11);
static_assert(report_interval(13 * 1024 * 1024).count() == 52);
static_assert(report_interval(64 * 1024 * 1024).count() == 60);

int main(int argc, char **argv)
{
	if (argc != 3 && argc != 4) return 2;
	std::signal(SIGTERM, stop);
	fs::create_directories(argv[1]);
	const ScanPolicy policy({}, {});
	IoPacer pacer;
	Index index(argv[1], policy, pacer, true, argv[2], argc == 4, argc == 4 ? argv[3] : "");
	while (!stopping) {
		index.checkpoint();
		std::this_thread::sleep_for(std::chrono::seconds(1));
	}
	index.finish();
}
