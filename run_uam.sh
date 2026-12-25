#!/bin/bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
cd "$SCRIPT_DIR"

bundle_candidates=(
    "Builds/universal_agent_manager.app"
    "Builds/app/universal_agent_manager.app"
)

if [ -d "Builds" ]; then
    while IFS= read -r bundle; do
        bundle_candidates+=("$bundle")
    done < <(find Builds -mindepth 2 -maxdepth 2 -name "universal_agent_manager.app" | sort)
fi

for bundle in "${bundle_candidates[@]}"; do
    if [ -d "$bundle" ]; then
        # Drop code_sign_clone copies left by earlier launches (#684).
        python3 scripts/prune_code_sign_clones.py || true
        echo "Launching $bundle"
        open "$bundle"
        exit 0
    fi
done

echo "No macOS UAM app bundle was found."
echo "Build the complete app first. The script checks for the tools it needs, which include Zig and MinGW-w64"
echo "for the SSH helpers, and says how to install any that are missing:"
echo "  ./build.sh"
echo "Or build for local development, without the SSH helpers for other computers:"
echo "  npm --prefix UI-V2 ci"
echo "  cmake -S . -B Builds/dev -DUAM_PACKAGE_REMOTE_RUNNERS=OFF"
echo "  cmake --build Builds/dev --config Release"
exit 1
