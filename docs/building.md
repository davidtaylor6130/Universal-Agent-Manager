# Building UAM

Use the repository [agent commands](../AGENTS.md) for ordinary iteration and the [build configurator](../tools/build-configurator/README.md) for a selected feature profile. Reuse one isolated build folder inside Builds; build and test output is not user acceptance. [Build flags](build-flags.md) owns the exclusion agreement. The detailed commands below are developer reference, so they are intentionally longer than feature paragraphs.

## Build from source

Open **Build UAM.command** on macOS or **Build UAM.bat** on Windows for the browser configurator. It checks prerequisites, selects providers and optional features, builds into a separate folder inside `Builds/`, and offers Launch after success. [Configurator instructions and feature flags](../tools/build-configurator/README.md).

Requirements:

- CMake 3.24 or newer; 4.2 or newer to use Visual Studio 2026 as the CMake generator
- A C++20 compiler
- Node.js 20.19 or a later 20 release, or 22.12 or newer, with npm
- Internet access during the first configure so CMake can fetch CEF and `nlohmann/json`
- Xcode command-line tools on macOS, or MSVC Build Tools on Windows
- macOS 13 or newer to run the app: the bundled CEF 156 framework requires it, and every bundle declares it as `LSMinimumSystemVersion`. CMake sets `CMAKE_OSX_DEPLOYMENT_TARGET` to the same `13.0` (`UAM_MACOS_MINIMUM_VERSION`) before `project()` unless one is given, and rejects a higher one, so a build runs on macOS 13 whichever macOS built it
- The provider CLIs you intend to run: `gemini`, `codex`, `claude`, `opencode`, `copilot`, or `agy`

CMake requires build directories inside `Builds/`. CLion's default `cmake-build-*` directories are also accepted.

### Frontend

```bash
npm --prefix UI-V2 ci
npm --prefix UI-V2 run test
npm --prefix UI-V2 run build
```

Do not open `UI-V2/dist/index.html` directly. The frontend expects the native CEF bridge.

For the isolated SVN composer service fixtures, configure the same root project with `-DUAM_BUILD_TESTS=ON -DUAM_SVN_BRANCH_TESTS_ONLY=ON -DUAM_PACKAGE_REMOTE_RUNNERS=OFF`, then build `uam_svn_branch_tests` and run CTest. This avoids CEF downloads and provider/runner processes, so it also configures on Linux; CTest also registers `uam_svn_branch_integration` (`tests/svn_branch_integration.py`), which uses disposable `file://` repositories and a private SVN configuration. Without `svn` and `svnadmin` it reports Skipped, or fails when `UAM_REQUIRE_SVN=1`, as in CI. Set `UAM_SVN_BRANCH_TESTS_ONLY=OFF` before using that build folder for normal native targets.

The same configuration builds `uam_svn_branch_create_tests` for SVN branch creation; CTest runs its fake-repository cases as `uam_svn_branch_create` and its real-svn script `tests/svn_branch_create_integration.py` (disposable `file://` repositories only) as `uam_svn_branch_create_integration`, which reports Skipped without `svn` and `svnadmin`.

The opt-in Custom ACP agent's tests build the same way with `-DUAM_BUILD_TESTS=ON -DUAM_CUSTOM_ACP_TESTS_ONLY=ON -DUAM_PACKAGE_REMOTE_RUNNERS=OFF`, also on Linux: build `uam_custom_acp_agent_tests` and run CTest, which starts `tests/fixtures/custom_acp_agent.py` with the found Python 3 as a real stdio agent. No CEF, app or provider CLI is involved. Full test builds run the same case through `tests/custom_acp`. Configure the app with `-DUAM_ENABLE_RUNTIME_CUSTOM_ACP=ON` to include the agent itself.

### Local development build

Disable remote-helper packaging when you only need a local development build:

Keep this build folder between edits and rerun only `cmake --build`; native and frontend
inputs are tracked automatically. Run `npm ci` again only when the lockfile changes.
Make/Ninja builds use an installed `ccache` automatically; with ccache 4.8+ worktrees that use the same build-folder name share its cache. Agent verification commands,
including focused cases and the parallel full native inventory, are in [AGENTS.md](../AGENTS.md).

```bash
npm --prefix UI-V2 ci
cmake -S . -B Builds/dev \
  -DUAM_BUILD_TESTS=OFF \
  -DUAM_PACKAGE_REMOTE_RUNNERS=OFF
cmake --build Builds/dev --config Release --parallel 4
```

Make and Ninja pick the build type when configuring and ignore `--config`. A configure that names no `CMAKE_BUILD_TYPE` now uses Release; before, it compiled the app without optimisation and without `NDEBUG`. Pass `-DCMAKE_BUILD_TYPE=Debug` for a debug build with those generators. An existing Make or Ninja build folder whose cached build type is empty becomes a Release build the next time it is configured, and rebuilds its objects once.

On Windows, run the same commands in the **x64 Native Tools Command Prompt** that Visual Studio adds to the Start menu. It works for every edition and version, including Build Tools:

```bat
npm --prefix UI-V2 ci
cmake -S . -B Builds\dev -A x64 -DUAM_BUILD_TESTS=OFF -DUAM_PACKAGE_REMOTE_RUNNERS=OFF
cmake --build Builds\dev --config Release --parallel 4
```

The Windows app runs inside the Chromium sandbox through CEF's `bootstrap.exe` layout: UAM builds as `universal_agent_manager.dll`, and `universal_agent_manager.exe` beside it is CEF's bootstrap, renamed, which loads that DLL. Run the `.exe` as before. The build needs `mt.exe` from the Windows SDK; CMake takes it from the MSVC developer environment or finds it in the installed SDK. Sign the `.exe`, the `.dll` and `chrome_elf.dll` with one certificate or leave all three unsigned; see [security](reference/security-enterprise.md#known-gaps).

### Build scripts

`./build.sh` on macOS and `.\build.ps1` on Windows build the complete desktop app from a downloaded source folder. They need no earlier setup: before changing anything they look for every tool the build needs, list each missing one with the command that installs it, and in the menu offer to run the Homebrew or winget commands for you. If Windows blocks scripts, start it with `powershell -ExecutionPolicy Bypass -File build.ps1`.

```bash
./build.sh                                      # menu
./build.sh --yes                                # everything, no questions
./build.sh --yes --without antigravity,copilot  # leave providers out
```

| macOS | Windows | What it does |
| --- | --- | --- |
| `--yes` | `-Yes` | Builds straight away, with no menu and no questions. |
| `--without NAME` | `-Without NAME` | Leaves out Gemini, Codex, Claude Code, OpenCode, Copilot or Antigravity (`gemini`, `codex`, `claude`, `opencode`, `copilot`, `antigravity`; separate several with commas). At least one must stay. |
| `--skip-ssh-helpers` | `-SkipSshHelpers` | Leaves out the helpers UAM installs on Linux and Windows SSH hosts, so UAM cannot set up or update such a host. |
| | `-RemoteRunnerArchiveDirectory FOLDER` | Takes the SSH helpers from ZIP files in this folder instead of downloading them. |
| | `-Offline` | Downloads no SSH helpers and skips the provenance check of supplied ones. |
| `--help` | `-Help` | Lists the options. |

Leaving a provider out applies to the SSH helpers too. `build.sh` compiles the helpers itself with the same choices. `build.ps1` cannot compile Linux helpers and the published ones contain every provider, so a Windows build that leaves a provider out has no SSH helpers unless you supply ones built without it: build them on a Mac with the same `--without`, put each `Builds/remote-artifacts/<platform>` folder's four files in its own `UAM-runner-<platform>.zip`, and pass them with `-RemoteRunnerArchiveDirectory FOLDER -Offline`.

`build.ps1` finds Visual Studio 2022 or 2026 itself, including Build Tools and Preview editions, and says which workload to add when the C++ tools are missing. `UAM_VCVARS64` names a specific `vcvars64.bat` instead. When the installed CMake does not know that Visual Studio version, it builds with Ninja, which keeps the `Builds\Release` folder.

A build that stops while it is being prepared for the first time removes the half-written CMake cache, so running the script again is enough. Downloads and finished builds stay.

On macOS the SSH helpers need [Zig](https://ziglang.org/) and MinGW-w64 (`brew install zig mingw-w64`); `--skip-ssh-helpers` does not.

Linux helper compilation, static archive creation and archive indexing all use Zig;
macOS `ar` and `ranlib` cannot supply the ELF archive index. The checked-in wrappers
under `cmake/` pass arguments directly to `zig ar` and `zig ranlib`. Set `UAM_ZIG`
to a specific Zig executable when needed. Windows helpers retain MinGW-w64's tools.

### Release-compatible direct build

Full app packaging fails closed unless each of these folders has its helper, `uam-runner.sha256`, `uam-runner.version` and `uam-runner.manifest.json`:

```text
Builds/remote-artifacts/
  linux-arm64/
  linux-x86_64/
  windows-x86_64/
```

After populating that directory, build with:

```bash
npm --prefix UI-V2 ci
cmake -S . -B Builds \
  -DUAM_REMOTE_RUNNER_ARTIFACT_DIR="$PWD/Builds/remote-artifacts"
cmake --build Builds --config Release --parallel 4
```

Helpers belong to the source they were built from. When the source has changed since, the configure stops with "Remote helper source mismatch" and says what to do: run `./build.sh`, which rebuilds them, or `.\build.ps1`, which fetches matching ones, or add `-DUAM_PACKAGE_REMOTE_RUNNERS=OFF` to build without them.

The Windows ZIP is the build output folder without its by-products: `scripts/package_windows.ps1` leaves out every program except `universal_agent_manager.exe`, the linker's files (`.lib`, `.exp`, `.pdb`, `.ilk`) and the SSH helper's own build output, whose shipped copy is in `remote/`. The release and pull-request packages both use it, and the packaged-app smoke test fails when a program or linker file other than the app and its helpers is inside. `scripts/test_windows_package.ps1` checks both on any system with PowerShell 7.

The GitHub release workflow builds these helpers independently, verifies their reported version, attests each tagged runner archive's build provenance, and injects all three into each desktop package.

macOS builds with phone access bundle the companion HTTPS transport from a pinned Caddy release (`UAM_CADDY_VERSION` in `CMakeLists.txt`), downloaded and checked against its repository-pinned SHA-256 during configuration; a mismatch fails the build. A `caddy` on the build machine's PATH is never used. The packaged-app smoke test checks the bundled version.

On Windows, `.\build.ps1` acquires the three matching `UAM-runner-<platform>-<architecture>.zip` release assets before configuring the app. Each downloaded or supplied archive must pass `gh attestation verify` against the build provenance the release workflow signs for the exact `v<version>` tag, so the GitHub CLI must be installed and signed in; an archive without that provenance, including one from a release published before attestations, is refused. Existing artifacts are reused only after their SHA-256, exact application version, protocol and source fingerprint pass validation. Releases publish these small archives separately from desktop packages. Local builds and CI use `scripts/acquire_remote_runners.ps1` and the same four-file contract.

For an offline or unreleased source version, download that revision's three runner artifacts from CI. Put the runner, `uam-runner.sha256`, `uam-runner.version` and `uam-runner.manifest.json` files in each directory above, or provide the standalone ZIPs with `.\build.ps1 -RemoteRunnerArchiveDirectory C:\UAM-helpers -Offline`. `-Offline` skips the provenance check, so use it only for artifacts you obtained from this repository's CI yourself. Acquisition fails before CMake, names the missing platform or mismatched version and says how to go on; from the menu it offers to build without the helpers. It never substitutes an older helper.

## Tests and release gates

Run the local test suite without requiring packaged remote helpers:

```bash
npm --prefix UI-V2 ci
npm --prefix UI-V2 run test
npm --prefix UI-V2 run build

cmake -S . -B Builds/tests \
  -DCMAKE_BUILD_TYPE=Debug \
  -DUAM_BUILD_TESTS=ON \
  -DUAM_PACKAGE_REMOTE_RUNNERS=OFF
cmake --build Builds/tests --config Debug --parallel 4
ctest --test-dir Builds/tests -C Debug --output-on-failure
```

CI runs in tiers so a pull request gets a fast answer and the slow platform checks still run before anything ships.

Every pull request runs:

- A locked CycloneDX frontend SBOM check.
- Frontend tests and the production frontend build.
- Linux x86-64, Linux ARM64, and Windows x86-64 helper builds with version smoke tests.
- The build-flag UI rows and gate self-test when they are relevant.
- A native Release build, CTest and packaged-app smoke test on macOS ARM, and the complete native core inventory on macOS ARM, split across four shard jobs that share one uploaded test binary.
- On Windows x64 only when `scripts/select_native_tests.py` finds a change that can behave differently there (Windows-named files, the platform layer, sources whose old or new text contains a Windows or Apple platform conditional, shared build or test-runner inputs): the native Release build, CTest and smoke test, then four Windows shard jobs that share the built test binary and run the core cases whose test files reach a changed source. A change it cannot map runs every case.
- The Windows Computer Use check for computer-use changes.

Pull requests that change only Markdown, `LICENSE` or diagram files skip the native jobs. The provider CLI contract checks probe the latest published CLIs rather than repository code, so they run after relevant pushes and weekly. Every push to `main` or a release branch (`uam/v*`, so a new version needs no workflow change) additionally runs the full core suite on macOS Intel and Windows x64, and, when their files change, the 40 native build-flag rows (20 profiles on macOS and Windows) (release branches) and the Windows Computer Use check, so a platform-only regression appears on the base branch within one push. A pull request can still request the native build-flag rows with the `build-flags` label.

Native build jobs compile the core test binary while the helper builds are still running, then wait for the helper artifacts (`scripts/wait_for_remote_runners.py`) before building and packaging the app. Native CI jobs restore a per-platform `ccache` saved by the latest push to the base branch; pull requests read it without saving. The macOS Intel job is the exception: Homebrew has no prebuilt packages for that runner, so it uses no compiler cache, installs no SVN client and skips the real-svn cases, which macOS ARM, Windows and Linux run. Both macOS test jobs stop after three hours instead of GitHub's six. The cache may grow to 3 GB, so a full Windows build's objects fit without evicting entries mid-build, and entries unused for two days are dropped before a push saves it, and the native dependency caches (CEF and other fetched sources, including the sources each remote helper job and the two small Linux test jobs fetch, so a cache hit avoids the GitHub download) are likewise saved only by branch pushes, which release tag helper builds read from `main`; only the small npm cache can still be saved by a pull request that changes the lockfile. After each CI push a cleanup job deletes superseded copies, keeping the newest of each cache family on that branch, so the repository stays under the 10 GB Actions cache limit. Windows CI uses Ninja Multi-Config inside the MSVC developer environment so the cache applies there too, keeping the `Release/` output layout. A newer push to the same pull request cancels its older CI run. Actions from outside GitHub's own `actions/` organisation are pinned to a full commit SHA, with the release tag in a trailing comment. `python3 scripts/check_workflows.py` checks locally, without GitHub, that every workflow parses, that pushes to release branches start every workflow that runs on branch pushes, that every such action is pinned and that every job configuring CMake restores its fetched sources first (needs PyYAML). `tests/cmake_check_scripts_test.py` runs the CMake check scripts, including the SSH helper validation, with the CMake it is given and on every pull request, so they work on CMake 3.24 as well as 4. CI runs native core cases in two processes, with the wall-clock-budget cases in `tests/ci_serial.txt` running alone afterwards; each shard keeps that order for its share.

Release tags must match the numeric version in `UI-V2/package.json`, optionally followed by a prerelease suffix (for example `v5.0.0-alpha.1` for version `5.0.0`); the workflow keeps a release with a suffixed tag a GitHub prerelease, so it does not replace the latest release. Pushing a final tag starts nothing: publishing a GitHub release for it builds the packages and attaches them. Publish it with "Set as a pre-release" on; the workflow makes it the latest release once every file is attached, so nobody is offered a release without files. Without that mark, the workflow sets it as its first step. The release keeps the notes it was published with. Pushing a release candidate tag containing `-rc` (for example `v5.0.0-rc.1`) is the full release gate: it builds and tests every native case on macOS ARM, macOS Intel and Windows, runs all build-flag rows, and publishes nothing. Before publishing a final release, its commit must have a passed release candidate run. A release on that commit rebuilds and packages without repeating the native or frontend test runs; without one, the release runs them as before. The release job gates native core cases through one retry and `tests/ci_quarantine.txt` like CI, but keeps running every case serially. The release workflow publishes the two macOS archives, the Windows archive, and the frontend SBOM.
