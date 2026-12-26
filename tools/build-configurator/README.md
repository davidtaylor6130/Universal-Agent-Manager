# Build UAM

Open **Build UAM.command** on macOS or **Build UAM.bat** on Windows. A local browser page lets you select providers, optional features and a new output folder inside `Builds/`. The page needs Python 3; without it the launcher says how to install it and opens the terminal menu of `build.sh` or `build.ps1` instead.

Click **Check prerequisites**. It names every missing tool with the command that installs it: Node.js, CMake 3.24 or newer, Apple command line tools on macOS or Visual Studio Build Tools with **Desktop development with C++** on Windows. The configurator finds installed Visual Studio tools, including Build Tools and Preview editions, and initializes their environment itself. An internet connection is needed to download locked frontend packages, CEF and zlib when the toolchain does not already provide it. CMake dependency sources and binaries remain inside the selected build folder. Frontend dependencies are installed in the selected source folder’s `UI-V2/node_modules`.

Click **Build UAM**. Progress and the latest compiler output appear on the page. The full log is `<build-folder>/configurator-build.log`. After success, use **Launch UAM** or **Open build folder**. Launch starts this artifact directly with its own data folder at `<build-folder>/data`, so it can run beside an installed UAM. Keep the launcher window open until the build finishes. Builds never install or update provider CLIs; selected providers still need their own CLI installation to run chats.

The configurator protects existing build directories. It reuses only output marked with `.uam-configurator`. Choose another folder to keep separate configurations. macOS builds target the current Mac's architecture. Windows builds use the installed Visual Studio desktop toolchain. Existing developer commands work unchanged.

## Optional feature flags

All six provider flags and the feature flags below default to **ON** unless marked opt-in. The configurator passes an explicit flag for every provider, so one you untick is left out of the app and its SSH helper. Set at least one `UAM_ENABLE_RUNTIME_<GEMINI|CODEX|CLAUDE|OPENCODE|COPILOT|ANTIGRAVITY>_CLI=ON`.

| CMake flag | ON includes | OFF excludes |
| --- | --- | --- |
| `UAM_ENABLE_COMPUTER_USE` | Capture/input platform code, MCP server, macOS Computer Use app, cursor/policy resources and UI controls | Native capture/input dependencies and companion artifacts; MCP invocation and controls are unavailable |
| `UAM_ENABLE_SSH` | Remote connection support and the current platform's SSH helper | SSH connection admission, remote host controls and bundled remote helper artifacts |
| `UAM_ENABLE_VCS_ADAPTERS` (opt-in, default **OFF**) | External VCS adapter registration and approval on the Version control settings page, and allowed adapters as read-only systems in the commit panel | The adapter registry and launcher, their bridge actions, the Adapters section and the commit panel's adapter choices |
| `UAM_ENABLE_MOBILE_COMPANION` | Companion HTTP server and optional Caddy HTTPS resources | Companion server source, phone access controls and HTTPS resources |

Excluded providers and features are compiled out of the interface bundle and their native sources, bridge actions and configuration-folder reads are removed; shared native runtime and state code still names them, so the stricter [product agreement](../../docs/build-flags.md) of no mention in the resulting application is not yet met for native artifacts. `scripts/check_build_flag_leaks.py --build-dir <folder>` reports what remains for a selected profile. A disabled feature cannot be enabled through saved settings or bridge requests. Rebuilding with a feature OFF removes its old generated bundle artifacts.

`UAM_PACKAGE_REMOTE_RUNNERS=ON` validates and packages helper artifacts for every supported remote platform. It requires SSH ON and matching files in `UAM_REMOTE_RUNNER_ARTIFACT_DIR`. The configurator uses OFF, which packages only the helper built for the current platform when SSH is enabled. Add cross-platform helper artifacts through the documented developer/release pipeline. `UAM_RUNNER_ONLY=ON` also requires SSH ON.

Example local build with only Codex and no optional features:

```sh
cmake -S . -B Builds/minimal -DUAM_PACKAGE_REMOTE_RUNNERS=OFF -DUAM_ENABLE_RUNTIME_CODEX_CLI=ON -DUAM_ENABLE_COMPUTER_USE=OFF -DUAM_ENABLE_SSH=OFF -DUAM_ENABLE_MOBILE_COMPANION=OFF -DUAM_ENABLE_RUNTIME_GEMINI_CLI=OFF -DUAM_ENABLE_RUNTIME_CLAUDE_CLI=OFF -DUAM_ENABLE_RUNTIME_OPENCODE_CLI=OFF -DUAM_ENABLE_RUNTIME_COPILOT_CLI=OFF -DUAM_ENABLE_RUNTIME_ANTIGRAVITY_CLI=OFF
cmake --build Builds/minimal --config Release --target universal_agent_manager
```

The default build configuration enables all six providers, computer use, SSH and phone access; the opt-in features (external VCS adapters, webhook triggers and the custom ACP agent) stay off until their flag is set. CI and release verification must check the actual selected artifact profile. The configurator workflow runs its focused unit tests without additional application builds. Configurator regressions run with `python3 tools/build-configurator/test_configurator.py`, and those of `build.sh` and `build.ps1` with `python3 tools/build-configurator/test_build_scripts.py`, which replaces every build tool with a stand-in.

Local configurator, `build.sh` and `build.ps1` builds reserve one `X.Y.Z-alpha-Q` version per requested build. Linked worktrees share a locked counter in the main checkout’s ignored `Builds/local-versions/` folder. A network share that refuses file locks, such as SMB on macOS, still works: the lock then sits in this computer’s temporary folder, so its own builds never share a number, and only two computers building from the same share at the same moment could show the same label. The release version and remote runner protocol version stay unchanged. To reserve a version for separately packaged local artifacts without starting a build:

```sh
cmake -DUAM_SOURCE_DIR="/absolute/path/to/source" -P cmake/local_build_version.cmake
```

Pass the returned version as `-DUAM_LOCAL_BUILD_VERSION=X.Y.Z-alpha-Q` when configuring to label the macOS bundle and frontend build identifier. A corrupt counter stops allocation instead of recycling a number. Allocator regressions run with `python3 tools/build-configurator/test_local_build_version.py`.
