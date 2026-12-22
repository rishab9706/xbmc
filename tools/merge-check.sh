#!/usr/bin/env bash
#
# Report the upstream changes that can affect this fork, and optionally
# build/run the test suite after merging.
#
# Usage: tools/merge-check.sh [options]
#
# Options:
#   --upstream REF     Upstream ref to compare against (default: upstream/master)
#   --no-fetch         Do not fetch the upstream remote before reporting
#   --verify           Configure with ENABLE_TESTING=ON, build kodi-test, run tests
#   --build-dir DIR    Build directory to use with --verify (default: build)
#   -h, --help         Show this help

set -euo pipefail

repo_root=$(git rev-parse --show-toplevel)
cd "$repo_root"

upstream="upstream/master"
do_fetch=1
verify=0
build_dir="build"

usage()
{
  sed -n '3,13p' "$0" | sed 's/^# \{0,1\}//'
}

while [[ $# -gt 0 ]]; do
  case "$1" in
    --upstream)
      [[ $# -ge 2 ]] || { echo "error: --upstream requires a ref" >&2; exit 2; }
      upstream=$2
      shift 2
      ;;
    --no-fetch)
      do_fetch=0
      shift
      ;;
    --verify)
      verify=1
      shift
      ;;
    --build-dir)
      [[ $# -ge 2 ]] || { echo "error: --build-dir requires a directory" >&2; exit 2; }
      build_dir=$2
      shift 2
      ;;
    -h|--help)
      usage
      exit 0
      ;;
    *)
      echo "error: unknown option: $1" >&2
      usage >&2
      exit 2
      ;;
  esac
done

# Shared files modified by the fork that upstream has also changed since the
# fork diverged are the most likely source of merge conflicts.
#
# Watch paths cover shared interfaces consumed by the libplacebo renderer.
watch_paths=(
  xbmc/cores/VideoPlayer/VideoRenderers
  xbmc/cores/VideoPlayer/DVDCodecs/Video
  xbmc/cores/VideoPlayer/VideoSettings.h
  xbmc/cores/VideoPlayer/VideoSettings.cpp
  xbmc/cores/IPlayer.h
  xbmc/windowing
  xbmc/settings
  xbmc/video
  system/settings/settings.xml
  addons/resource.language.en_gb/resources/strings.po
  CMakeLists.txt
  cmake/modules/FindLibplacebo.cmake
)

if [[ $do_fetch -eq 1 ]]; then
  remote=${upstream%%/*}
  if git remote get-url "$remote" >/dev/null 2>&1; then
    echo "Fetching $remote..."
    git fetch --quiet "$remote"
  fi
fi

if ! git rev-parse --verify --quiet "${upstream}^{commit}" >/dev/null; then
  echo "error: upstream ref '$upstream' not found" >&2
  exit 1
fi

base=$(git merge-base HEAD "$upstream")
echo
echo "Merge base: $base"
echo "Upstream:   $upstream ($(git rev-parse --short "$upstream"))"
echo

mapfile -t shared_files < <(
  LC_ALL=C comm -12 \
    <(git diff --name-only "$base..$upstream" | LC_ALL=C sort) \
    <(git diff --name-only "$base..HEAD" | LC_ALL=C sort)
)

echo "=== Files changed on both sides (${#shared_files[@]}) ==="
if [[ ${#shared_files[@]} -eq 0 ]]; then
  echo "(none)"
else
  printf '%s\n' "${shared_files[@]}"
fi
echo

mapfile -t watch_commits < <(
  git log --oneline --no-merges "$base..$upstream" -- "${watch_paths[@]}"
)

echo "=== Incoming non-merge commits touching watch paths (${#watch_commits[@]}) ==="
if [[ ${#watch_commits[@]} -eq 0 ]]; then
  echo "(none)"
else
  printf '%s\n' "${watch_commits[@]}"
fi
echo

if [[ $verify -eq 0 ]]; then
  echo "After merging, run this script with --verify to build and run the tests."
  exit 0
fi

if [[ ! -f "$build_dir/CMakeCache.txt" ]]; then
  echo "error: '$build_dir' is not a configured build directory" >&2
  echo "configure it first, or pass --build-dir DIR" >&2
  exit 1
fi

jobs=$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)

echo "=== Configuring tests in $build_dir ==="
cmake -S "$repo_root" -B "$build_dir" -DENABLE_TESTING=ON

echo "=== Building kodi-test ==="
cmake --build "$build_dir" --target kodi-test -j "$jobs"

echo "=== Running tests ==="
ctest --test-dir "$build_dir" --output-on-failure

cat <<'EOF'

=== Manual smoke check on a GPU machine ===
- HDR10 clip, Dolby Vision clip, and 24fps clip
- Repeated seek/flush
- Resolution change, zoom/pixel ratio, motion interpolation
- 3DLUT/ICC/VCGT toggles
- Check the debug log for renderer errors, assertions, queue stalls, HDR fallback
EOF
