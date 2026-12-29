#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
SDL_TAG="${SDL_TAG:-release-3.4.22}"
SDL_REPO="${SDL_REPO:-https://github.com/libsdl-org/SDL.git}"
DEST_DIR="${1:-${REPO_ROOT}/build/android-deps/SDL}"

if [[ -f "${DEST_DIR}/CMakeLists.txt" ]]; then
    echo "SDL3 already present at ${DEST_DIR}"
    exit 0
fi

mkdir -p "$(dirname "${DEST_DIR}")"
echo "Cloning SDL3 (${SDL_TAG}) into ${DEST_DIR}..."
git clone --depth 1 --branch "${SDL_TAG}" --progress "${SDL_REPO}" "${DEST_DIR}"
echo "Fetched SDL3 (${SDL_TAG}) into ${DEST_DIR}"
