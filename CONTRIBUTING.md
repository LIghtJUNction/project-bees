# Contributing to Project Bees

Thanks for helping improve Project Bees. 中文和英文贡献均欢迎，优先提交边界明确、可复现的小改动。

## Scope and workflow

- This repository covers Btrfs filesystem, worktree discovery, cooperative control and bounded deduplication. Search existing issues and PRs first; for substantial design changes, describe the intended behavior and trade-offs before writing a large patch.
- Fork or create a focused branch from the default branch. Keep one independent change per PR; explain the motivation, compatibility and failure cases.
- Read the README and the repository's existing development and CI guidance. Keep generated builds, local configuration, secrets and unrelated changes out of the patch.
- Add regression coverage where behavior changes. Reviewers need concrete evidence, not a claim that an AI agent or a test has validated everything. Human and AI-assisted contributions follow the same evidence standard.

## Build and test

Linux; C++17 compiler, make, SQLite development headers and the repository's declared build prerequisites.

`make` builds the scanner. `make test-project-bees-control` exercises cooperative controls without scanning host mounts. Run `make test-project-bees` only on a disposable Btrfs checkout or explicit test directory (see README for PROJECT_BEES_TEST_DIR).

Provide the kernel and Btrfs versions, test filesystem layout, scan scope, expected extent behavior and a minimal disposable fixture. Keep real files, paths, mount credentials and production repositories out of test reports. Do not run deduplication against a contributor's real storage.

If a check requires hardware, a GUI, a network service or other unavailable prerequisites, report what was run and what remains unverified. Never fabricate results.

## Reports and pull requests

Use the issue and PR templates to provide a minimal reproduction, expected behavior, actual evidence and checks. Treat other contributors respectfully. Report security-sensitive vulnerabilities privately through the repository's GitHub private vulnerability reporting if enabled, or contact a maintainer privately before disclosure. Avoid posting private files, credentials or sensitive logs.

Contributions must be yours to submit and compatible with the existing GPL-3.0 repository license. Preserve copyright and license notices. Maintainers retain review and release decisions.
