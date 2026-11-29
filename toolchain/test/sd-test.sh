#!/bin/bash
# New file (no macuda origin).
set -u
R=$(cd "${1:-$(dirname "$0")/../..}" && pwd)
T=$(mktemp -d "/private/tmp/sd-test.XXXXXX") || exit 2
trap 'rm -rf -- "$T"' EXIT
n=0; f=0
check() { n=$((n + 1)); if eval "$1"; then :; else f=$((f + 1)); echo "FAIL: $2"; sed 's/^/      /' "$T/out" | tail -3; fi; }
g() { git -c user.name=sd-test -c user.email=sd-test@invalid -c init.defaultBranch=main -c advice.detachedHead=false "$@"; }

mkdir -p "$T/repo/toolchain/patches" "$T/repo/third_party" "$T/up"
cp "$R/toolchain/lib.sh" "$R/toolchain/sd.sh" "$R/toolchain/fetch-sd.sh" "$R/toolchain/link-llama.sh" "$T/repo/toolchain/"

L=$T/repo/third_party/llama.cpp
mkdir -p "$L/ggml" "$L/src" && echo 'project(ggml)' > "$L/ggml/CMakeLists.txt" && echo x > "$L/src/y"
g init -q "$L" && g -C "$L" add -A && g -C "$L" commit -qm llama
LSHA=$(git -C "$L" rev-parse HEAD)

U=$T/up/sd
mkdir -p "$U/src" && seq 1 40 | sed 's/^/int a/;s/$/;/' > "$U/src/a.c" && printf 'int b = 1;\n' > "$U/src/b.c"
g init -q "$U" && g -C "$U" add -A && g -C "$U" update-index --add --cacheinfo "160000,$LSHA,ggml" && g -C "$U" commit -qm sd
SSHA=$(git -C "$U" rev-parse HEAD)
sed -i '' 's/^int a3;/int a3x;/' "$U/src/a.c"
{ echo "Origin: sd-test synthetic patch."; git -C "$U" diff -- src; } > "$T/repo/toolchain/patches/stable-diffusion.cpp-upstream-ggml.patch"
git -C "$U" checkout -q -- src/a.c
printf 'int b = 9;\n' > "$T/b-edit"
g -C "$U" commit -q --allow-empty -m other
OSHA=$(git -C "$U" rev-parse HEAD)
g -C "$U" checkout -q "$SSHA"

sed -e "s/^ICUDA_SD_COMMIT=.*/ICUDA_SD_COMMIT=$SSHA/" -e "s/^ICUDA_LLAMA_COMMIT=.*/ICUDA_LLAMA_COMMIT=$LSHA/" \
  "$R/toolchain/pins.env" > "$T/repo/toolchain/pins.env"
FS=$T/repo/toolchain/fetch-sd.sh SD=$T/repo/toolchain/sd.sh D=$T/repo/third_party/stable-diffusion.cpp

bash "$FS" --from "$U" --dest "$T/repo/third_party/../../escaped" > "$T/out" 2>&1; rc=$?
check '[ "$rc" != 0 ] && [ ! -e "$T/escaped" ] && grep -q "inside .*third_party" "$T/out"' "fetch-sd: --dest cannot escape third_party"
bash "$FS" --from "$U" > "$T/out" 2>&1; rc=$?
check '[ "$rc" = 0 ] && [ "$(git -C "$D" rev-parse HEAD)" = "$SSHA" ] && [ "$(readlink "$D/ggml")" = ../llama.cpp/ggml ]' "fetch-sd: offline clone at the pin with ggml -> ../llama.cpp/ggml (rc $rc)"
bash "$FS" --from "$U" > "$T/out" 2>&1; rc=$?
check '[ "$rc" = 0 ] && grep -q "already at the pin" "$T/out"' "fetch-sd: a second run leaves the pinned checkout alone"
g clone -q "$U" "$T/repo/third_party/other" && g -C "$T/repo/third_party/other" checkout -q "$OSHA"
bash "$FS" --from "$U" --dest "$T/repo/third_party/other" > "$T/out" 2>&1; rc=$?
check '[ "$rc" != 0 ] && grep -q "not pinned" "$T/out"' "fetch-sd: an existing checkout at another commit is refused"

sdrun() { bash "$SD" --dry-run --jobs 1 --build "$T/build" "$@" build > "$T/out" 2>&1; }
sdrun; rc=$?
check '[ "$rc" = 0 ] && grep -q "apply .*stable-diffusion.cpp-upstream-ggml.patch" "$T/out" && grep -q "cmake -S" "$T/out" && grep -q "SD_SERVER_BUILD_FRONTEND=OFF" "$T/out" && [ -z "$(git -C "$D" diff --name-only --ignore-submodules=all)" ]' "sd.sh: a pristine pinned checkout plans the patch and the build, and a dry run edits nothing (rc $rc)"
git -C "$D" apply "$T/repo/toolchain/patches/stable-diffusion.cpp-upstream-ggml.patch"
sdrun; rc=$?
check '[ "$rc" = 0 ] && grep -q "already applied" "$T/out"' "sd.sh: the patch already applied is accepted (rc $rc)"
cp "$T/b-edit" "$D/src/b.c"
sdrun; rc=$?
check '[ "$rc" != 0 ] && grep -q "neither the pinned commit" "$T/out" && grep -q "src/b.c" "$T/out"' "sd.sh: a foreign edit beside the applied patch is refused (rc $rc)"
git -C "$D" checkout -q -- src/a.c
sdrun; rc=$?
check '[ "$rc" != 0 ] && grep -q "neither the pinned commit" "$T/out"' "sd.sh: a foreign edit on an unpatched checkout is refused (rc $rc)"
git -C "$D" checkout -q -- src/b.c
sed -i '' 's/^int a3;/int a3y;/' "$D/src/a.c"
sdrun; rc=$?
check '[ "$rc" != 0 ] && grep -q "neither the pinned commit" "$T/out"' "sd.sh: an edit that conflicts with the patch is refused (rc $rc)"
git -C "$D" checkout -q -- src/a.c
git -C "$D" apply "$T/repo/toolchain/patches/stable-diffusion.cpp-upstream-ggml.patch"
sed -i '' 's/^int a30;/int EVIL;/' "$D/src/a.c"
sdrun; rc=$?
check '[ "$rc" != 0 ] && grep -q "neither the pinned commit" "$T/out"' "sd.sh: the patch applied plus a foreign edit elsewhere in a patched file is refused (P1, rc $rc)"
git -C "$D" checkout -q -- src/a.c
echo evil > "$D/src/new.c"
sdrun; rc=$?
check '[ "$rc" != 0 ] && grep -q "untracked files" "$T/out" && grep -q "src/new.c" "$T/out"' "sd.sh: an untracked source file is refused (P2, rc $rc)"
rm "$D/src/new.c"
mkdir -p "$D/build-null/CMakeFiles" && echo x > "$D/build-null/CMakeFiles/x.cpp"
bash "$SD" --dry-run --jobs 1 build > "$T/out" 2>&1; rc=$?
check '[ "$rc" = 0 ]' "sd.sh: files in its own build directory inside the checkout are not edits (rc $rc)"
rm -rf "$D/build-null"

cp "$T/repo/toolchain/pins.env" "$T/pins.good"
sed -i '' "s/^ICUDA_SD_COMMIT=.*/ICUDA_SD_COMMIT=$OSHA/" "$T/repo/toolchain/pins.env"
sdrun; rc=$?
check '[ "$rc" != 0 ] && grep -q "not the pinned $OSHA" "$T/out"' "sd.sh: a checkout at another commit than the pin is refused (rc $rc)"
cp "$T/pins.good" "$T/repo/toolchain/pins.env"
sed -i '' "s/^ICUDA_LLAMA_COMMIT=.*/ICUDA_LLAMA_COMMIT=$SSHA/" "$T/repo/toolchain/pins.env"
sdrun; rc=$?
check '[ "$rc" != 0 ] && grep -q "not the pinned $SSHA" "$T/out"' "sd.sh: ggml from a llama.cpp checkout off its pin is refused (rc $rc)"
cp "$T/pins.good" "$T/repo/toolchain/pins.env"

rm "$D/ggml" && mkdir "$D/ggml"
sdrun; rc=$?
check '[ "$rc" != 0 ] && grep -q "must be a symlink" "$T/out"' "sd.sh: the empty submodule directory instead of the ggml symlink is refused (rc $rc)"
rmdir "$D/ggml" && ln -s ../no-such/ggml "$D/ggml"
sdrun; rc=$?
check '[ "$rc" != 0 ] && grep -q "must be a symlink" "$T/out"' "sd.sh: a dangling ggml symlink is refused (rc $rc)"
rm "$D/ggml" && ln -s ../llama.cpp/src "$D/ggml"
sdrun; rc=$?
check '[ "$rc" != 0 ] && grep -q "not the ggml directory" "$T/out"' "sd.sh: a ggml link to another directory of the pinned llama.cpp is refused (P3, rc $rc)"
rm "$D/ggml" && ln -s ../llama.cpp/ggml "$D/ggml"
echo extra > "$L/ggml/untracked.c"
sdrun; rc=$?
check '[ "$rc" != 0 ] && grep -q "untracked files" "$T/out" && grep -q "ggml/untracked.c" "$T/out"' "sd.sh: an untracked file inside llama.cpp/ggml is refused (P4, rc $rc)"
rm "$L/ggml/untracked.c"
sdrun; rc=$?
check '[ "$rc" = 0 ]' "sd.sh: the restored checkout is accepted again (rc $rc)"
echo 'x' >> "$L/ggml/CMakeLists.txt"
sdrun; rc=$?
check '[ "$rc" != 0 ] && grep -q "local edits" "$T/out"' "sd.sh: an edited llama.cpp ggml is refused (rc $rc)"
git -C "$L" checkout -q -- ggml/CMakeLists.txt

bash "$SD" --dry-run --build "$T/build" link > "$T/out" 2>&1; rc=$?
check '[ "$rc" != 0 ] && grep -q "no ARCH" "$T/out"' "sd.sh: link without --arch is refused before any step (rc $rc)"
bash "$SD" --dry-run --sd "$T/none" build > "$T/out" 2>&1; rc=$?
check '[ "$rc" != 0 ] && grep -q "fetch-sd.sh" "$T/out"' "sd.sh: a missing checkout names fetch-sd.sh (rc $rc)"

printf 'sd-test: %d checks run, %d failed\n' "$n" "$f"
[ "$f" = 0 ]
