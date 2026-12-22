#!/usr/bin/env bash
# Builds the complete macOS app. macOS ships bash 3.2, so nothing newer may be used here.

set -euo pipefail

cd "$(dirname "$0")"

ids=(gemini codex claude opencode copilot antigravity)
names=("Gemini CLI" "Codex CLI" "Claude Code CLI" "OpenCode CLI" "GitHub Copilot CLI" "Antigravity CLI")
flags=(
    UAM_ENABLE_RUNTIME_GEMINI_CLI
    UAM_ENABLE_RUNTIME_CODEX_CLI
    UAM_ENABLE_RUNTIME_CLAUDE_CLI
    UAM_ENABLE_RUNTIME_OPENCODE_CLI
    UAM_ENABLE_RUNTIME_COPILOT_CLI
    UAM_ENABLE_RUNTIME_ANTIGRAVITY_CLI
)
enabled=(ON ON ON ON ON ON)
ssh_helpers=ON
# A build folder set up without SSH has no use for helpers.
if grep -Eqs '^UAM_ENABLE_SSH:[A-Z]+=(OFF|0|NO|FALSE)$' Builds/CMakeCache.txt; then ssh_helpers=OFF; fi
show_menu=true

usage()
{
    cat <<'HELP'
Usage: ./build.sh [options]

Builds Universal Agent Manager for this Mac into Builds/universal_agent_manager.app.
Without options it shows a menu first. It checks every tool it needs before it changes anything.

Options:
  --yes                Build straight away, with no menu and no questions.
  --without NAME       Leave an AI provider out of the app and its SSH helpers. NAME is gemini,
                       codex, claude, opencode, copilot or antigravity. Separate several with commas.
  --skip-ssh-helpers   Leave out the helpers UAM installs on Linux and Windows SSH hosts. Zig and
                       MinGW-w64 are then not needed, but UAM cannot set up or update an SSH host.
  --help               Show this help.
HELP
}

fail()
{
    echo >&2
    echo "$1" >&2
    exit 1
}

enabled_count()
{
    local state count=0
    for state in "${enabled[@]}"; do
        if [[ "$state" == ON ]]; then count=$((count + 1)); fi
    done
    echo "$count"
}

exclude()
{
    local name="$1" i
    for i in "${!ids[@]}"; do
        if [[ "${ids[$i]}" == "$name" ]]; then
            enabled[i]=OFF
            return
        fi
    done
    fail "Unknown provider '$name'. Choose from: ${ids[*]}."
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --yes) show_menu=false ;;
        --without)
            [[ $# -ge 2 ]] || fail "--without needs a provider name: ${ids[*]}."
            for name in ${2//,/ }; do exclude "$name"; done
            shift
            ;;
        --skip-ssh-helpers) ssh_helpers=OFF ;;
        -h | --help) usage; exit 0 ;;
        *) usage >&2; fail "Unknown option: $1" ;;
    esac
    shift
done
[[ "$(enabled_count)" -gt 0 ]] || fail "At least one provider must stay in the build."

[[ "$(uname -s)" == Darwin ]] || fail "build.sh supports macOS. Use build.ps1 on Windows."

while [[ "$show_menu" == true ]]; do
    echo
    echo "Universal Agent Manager build (macOS)"
    echo "AI providers. ON includes one, OFF leaves it out of the app and its SSH helpers:"
    for i in "${!ids[@]}"; do
        printf '  %d) [%s] %s\n' "$((i + 1))" "${enabled[$i]}" "${names[$i]}"
    done
    echo "SSH helpers. ON lets UAM set up Linux and Windows SSH hosts, but needs Zig and MinGW-w64:"
    echo "  S) [$ssh_helpers] SSH helpers"
    echo "  B) Build - check the tools, then build the app with the choices above"
    echo "  Q) Quit  - stop without changing anything"
    read -r -p "Switch an option or build: " choice || fail "The menu got no answer. Use ./build.sh --yes to build without it; --help lists the options."

    case "$choice" in
        [1-6])
            index=$((choice - 1))
            if [[ "${enabled[$index]}" == OFF ]]; then
                enabled[index]=ON
            elif [[ "$(enabled_count)" -eq 1 ]]; then
                echo "At least one provider must stay ON."
            else
                enabled[index]=OFF
            fi
            ;;
        [Ss]) if [[ "$ssh_helpers" == ON ]]; then ssh_helpers=OFF; else ssh_helpers=ON; fi ;;
        [Bb]) break ;;
        [Qq]) exit 0 ;;
        *) echo "Choose 1-6, S, B or Q." ;;
    esac
done

# Every missing tool is reported at once, before anything is changed.
missing=""
brew_packages=""

need()
{
    missing+="  - $1"$'\n'
    if [[ -n "${2:-}" ]]; then
        missing+="      brew install $2"$'\n'
        brew_packages+=" $2"
    fi
}

# Usage: version_at_least "cmake version 3.28.3" 3 24
version_at_least()
{
    [[ "$1" =~ ([0-9]+)\.([0-9]+) ]] || return 1
    (( BASH_REMATCH[1] > $2 || (BASH_REMATCH[1] == $2 && BASH_REMATCH[2] >= $3) ))
}

check_tools()
{
    local version
    missing=""
    brew_packages=""

    if ! xcode-select -p >/dev/null 2>&1; then
        need "Apple command line tools (the C++ compiler)"
        missing+="      xcode-select --install"$'\n'
    elif ! xcrun --find clang++ >/dev/null 2>&1; then
        need "a working Apple C++ compiler: $(xcrun --find clang++ 2>&1 | head -1 || true)"
        missing+="      sudo xcodebuild -license accept   (or xcode-select --install)"$'\n'
    fi

    version=$(cmake --version 2>/dev/null | head -1 || true)
    if [[ -z "$version" ]]; then
        need "CMake 3.24 or newer" cmake
    elif ! version_at_least "$version" 3 24; then
        need "CMake 3.24 or newer ($(command -v cmake) is ${version#cmake version })" cmake
    fi

    version=$(node --version 2>/dev/null || true)
    if [[ -z "$version" ]] || ! command -v npm >/dev/null; then
        need "Node.js 20.19+, 22.12+ or newer, with npm" node
    elif [[ "$version" == v21.* ]] || ! version_at_least "$version" 20 19 || { [[ "$version" == v22.* ]] && ! version_at_least "$version" 22 12; }; then
        need "Node.js 20.19+, 22.12+ or newer ($(command -v node) is $version)" node
    fi

    # Only a build folder or environment that already uses Ninja needs it. A folder remembers its own Ninja, such as CLion's.
    local cache program ninja_missing=false
    if [[ "${CMAKE_GENERATOR:-}" == Ninja* ]] && ! command -v ninja >/dev/null; then ninja_missing=true; fi
    for cache in Builds/CMakeCache.txt Builds/runner-*/CMakeCache.txt; do
        if grep -qs '^CMAKE_GENERATOR:INTERNAL=Ninja' "$cache"; then
            program=$(grep '^CMAKE_MAKE_PROGRAM:' "$cache" || true)
            command -v "${program#*=}" >/dev/null || command -v ninja >/dev/null || ninja_missing=true
        fi
    done
    if [[ "$ninja_missing" == true ]]; then need "Ninja, which this build folder or CMAKE_GENERATOR uses" ninja; fi

    if [[ "$ssh_helpers" == ON ]]; then
        if ! command -v "${UAM_ZIG:-zig}" >/dev/null; then
            if [[ -n "${UAM_ZIG:-}" ]]; then
                need "Zig: UAM_ZIG is set to $UAM_ZIG, which cannot be run"
            else
                need "Zig, for the Linux SSH helpers (or use --skip-ssh-helpers)" zig
            fi
        fi
        command -v x86_64-w64-mingw32-g++ >/dev/null || need "MinGW-w64, for the Windows SSH helper (or use --skip-ssh-helpers)" mingw-w64
    fi

    if [[ -n "$brew_packages" ]] && ! command -v brew >/dev/null; then
        need "Homebrew, which installs the tools above; see https://brew.sh"
        # shellcheck disable=SC2016 # Shown to the user, not run here.
        missing+='      /bin/bash -c "$(curl -fsSL https://raw.githubusercontent.com/Homebrew/install/HEAD/install.sh)"'$'\n'
    fi
    [[ -z "$missing" ]]
}

if ! check_tools; then
    echo
    echo "Missing tools, each with the command that installs it:"
    printf '%s' "$missing"
    if [[ "$show_menu" == true && -t 0 && -n "$brew_packages" ]] && command -v brew >/dev/null; then
        read -r -p "Install$brew_packages with Homebrew now? [y/N] " choice || choice=n
        if [[ "$choice" == [Yy]* ]]; then
            # shellcheck disable=SC2086 # A list of package names.
            brew install $brew_packages || true
            hash -r
            check_tools || printf '%s' $'\nStill missing:\n'"$missing"
        fi
    fi
    [[ -z "$missing" ]] || fail "Nothing was built. Install the missing tools, then run ./build.sh again."
fi

# A first configure that fails or is stopped leaves cached answers, such as a missing compiler, that would break the
# next run, so they are removed. Downloads and the results of finished builds stay.
unfinished=""
forget_unfinished_configure()
{
    if [[ -n "$unfinished" ]]; then
        rm -rf "$unfinished/CMakeCache.txt" "$unfinished/CMakeFiles" "$unfinished"/_deps/*-subbuild/CMake{Cache.txt,Files} Builds/runner-deps/*-subbuild/CMake{Cache.txt,Files}
    fi
}
trap forget_unfinished_configure EXIT

configure()
{
    local build_dir="$1" what="$2" advice="Nothing needs deleting: fix the cause and run ./build.sh again."
    shift 2
    if [[ -f "$build_dir/CMakeCache.txt" ]]; then
        advice="If this folder was last built from another place or computer, delete $build_dir/CMakeCache.txt and $build_dir/CMakeFiles first."
    else
        unfinished="$build_dir"
    fi
    cmake -S . -B "$build_dir" "$@" || fail "Preparing $what failed; the CMake error above says why. $advice"
    unfinished=""
}

provider_args=()
for i in "${!flags[@]}"; do
    provider_args+=("-D${flags[$i]}=${enabled[$i]}")
done

npm --prefix UI-V2 ci || fail "Installing the interface packages failed; the npm error above says why. Check the internet connection and run ./build.sh again."

remote_artifacts="$PWD/Builds/remote-artifacts"

build_remote_runner()
{
    local target="$1"
    local binary="$2"
    shift 2
    local build_dir="Builds/runner-$target"
    local artifact_dir="$remote_artifacts/$target"

    configure "$build_dir" "the $target SSH helper" \
        -DUAM_RUNNER_ONLY=ON \
        -DCMAKE_BUILD_TYPE=Release \
        -DUAM_FETCHCONTENT_BASE_DIR="$PWD/Builds/runner-deps" \
        "${provider_args[@]}" \
        "$@"
    cmake --build "$build_dir" --config Release --target uam_runner --parallel 4 || fail "Building the $target SSH helper failed; the error above says why. To build without the SSH helpers, use --skip-ssh-helpers."
    cmake -E make_directory "$artifact_dir"
    cmake -E copy_if_different "$build_dir/$binary" "$artifact_dir/$binary"
    cmake -E copy_if_different "$build_dir/uam-runner.sha256" "$artifact_dir/uam-runner.sha256"
    cmake -E copy_if_different "$build_dir/uam-runner.version" "$artifact_dir/uam-runner.version"
    cmake -E copy_if_different "$build_dir/uam-runner.manifest.json" "$artifact_dir/uam-runner.manifest.json"
}

if [[ "$ssh_helpers" == ON ]]; then
    zig_compiler=$(command -v "${UAM_ZIG:-zig}")
    export UAM_ZIG="$zig_compiler"
    export ZIG_GLOBAL_CACHE_DIR="${ZIG_GLOBAL_CACHE_DIR:-$PWD/Builds/zig-cache}"
    zig_args=(
        -DCMAKE_SYSTEM_NAME=Linux
        "-DCMAKE_C_COMPILER=$zig_compiler" -DCMAKE_C_COMPILER_ARG1=cc
        "-DCMAKE_CXX_COMPILER=$zig_compiler" -DCMAKE_CXX_COMPILER_ARG1=c++
        "-DCMAKE_PROJECT_INCLUDE=$PWD/cmake/zig-archive-tools.cmake"
        "-DCMAKE_AR=$PWD/cmake/zig-ar.sh"
        "-DCMAKE_RANLIB=$PWD/cmake/zig-ranlib.sh"
        "-DCMAKE_C_COMPILER_AR=$PWD/cmake/zig-ar.sh"
        "-DCMAKE_C_COMPILER_RANLIB=$PWD/cmake/zig-ranlib.sh"
        "-DCMAKE_CXX_COMPILER_AR=$PWD/cmake/zig-ar.sh"
        "-DCMAKE_CXX_COMPILER_RANLIB=$PWD/cmake/zig-ranlib.sh"
    )
    build_remote_runner linux-x86_64 uam-runner "${zig_args[@]}" -DCMAKE_SYSTEM_PROCESSOR=x86_64 \
        -DCMAKE_C_FLAGS=--target=x86_64-linux-musl \
        -DCMAKE_CXX_FLAGS=--target=x86_64-linux-musl
    build_remote_runner linux-arm64 uam-runner "${zig_args[@]}" -DCMAKE_SYSTEM_PROCESSOR=arm64 \
        -DCMAKE_C_FLAGS=--target=aarch64-linux-musl \
        -DCMAKE_CXX_FLAGS=--target=aarch64-linux-musl
    build_remote_runner windows-x86_64 uam-runner.exe \
        -DCMAKE_SYSTEM_NAME=Windows -DCMAKE_SYSTEM_PROCESSOR=x86_64 \
        -DCMAKE_C_COMPILER=x86_64-w64-mingw32-gcc \
        -DCMAKE_CXX_COMPILER=x86_64-w64-mingw32-g++
fi

# Choosing helpers also turns SSH back on in a folder that was set up without it.
app_args=("-DUAM_PACKAGE_REMOTE_RUNNERS=$ssh_helpers")
if [[ "$ssh_helpers" == ON ]]; then app_args+=(-DUAM_ENABLE_SSH=ON); fi

local_version=$(cmake "-DUAM_SOURCE_DIR=$PWD" -P cmake/local_build_version.cmake)

configure Builds "the app" -DCMAKE_BUILD_TYPE=Release -DUAM_BUILD_TESTS=OFF \
    "-DUAM_LOCAL_BUILD_VERSION=$local_version" \
    "${app_args[@]}" \
    "-DUAM_REMOTE_RUNNER_ARTIFACT_DIR=$remote_artifacts" \
    "${provider_args[@]}"
cmake --build Builds --config Release || fail "Building the app failed; the error above says why. Run ./build.sh again to continue from here."

echo
echo "Built UAM $local_version: Builds/universal_agent_manager.app"
if [[ "$ssh_helpers" == OFF ]]; then echo "It has no SSH helpers for Linux and Windows hosts, as chosen."; fi
echo "Open it with: open Builds/universal_agent_manager.app"
