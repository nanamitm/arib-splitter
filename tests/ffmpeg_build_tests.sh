#!/bin/sh
# Exercise the production build script in a disposable tree, without compiling
# FFmpeg or touching the checkout's configured dependencies and DLLs.
set -eu

repo_root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
mkdir -p "$repo_root/work"
test_root=$(mktemp -d "$repo_root/work/ffmpeg-build-tests.XXXXXX")
cleanup() {
    case "$test_root" in
        "$repo_root"/work/ffmpeg-build-tests.*) rm -rf -- "$test_root" ;;
    esac
}
trap cleanup EXIT
trap 'exit 1' HUP INT TERM

export TEST_ROOT="$test_root"
export TEST_ZLIB="$test_root/libz.a"
mkdir -p "$test_root/bin" "$test_root/ffmpeg/ffbuild" "$test_root/thirdparty/64"
touch "$TEST_ZLIB"
cat > "$test_root/bin/x86_64-w64-mingw32-gcc" <<'EOF'
#!/bin/sh
printf '%s\n' "$TEST_ZLIB"
EOF
cat > "$test_root/bin/make" <<'EOF'
#!/bin/sh
if [ "$1" = distclean ]; then
    exit 0
fi
touch "$TEST_ROOT/build-called"
exit "${TEST_MAKE_STATUS:-23}"
EOF
cat > "$test_root/ffmpeg/configure" <<'EOF'
#!/bin/sh
touch "$TEST_ROOT/configure-called"
echo 'test configure output'
exit "$TEST_CONFIGURE_STATUS"
EOF
chmod +x "$test_root/bin/"*
export PATH="$test_root/bin:$PATH"

run_build() {
    status=0
    (cd "$test_root" && sh "$repo_root/build_ffmpeg.sh" x64) > "$test_root/log" 2>&1 || status=$?
}
fail() {
    cat "$test_root/log"
    echo "FAIL: $*" >&2
    exit 1
}

export TEST_CONFIGURE_STATUS=37
run_build
[ "$status" -eq 37 ] || fail "configure failure must propagate its exit status (got $status)"
[ -f "$test_root/configure-called" ] || fail 'configure was not invoked'
[ ! -f "$test_root/build-called" ] || fail 'build ran after configure failed'
grep -q 'test configure output' "$test_root/log" || fail 'configure diagnostics were lost'

export TEST_CONFIGURE_STATUS=0
run_build
[ "$status" -ne 0 ] || fail 'make failure must fail the build script'
[ -f "$test_root/build-called" ] || fail 'successful configure did not reach make'
rm -f "$test_root/configure-called" "$test_root/build-called"

export TEST_ZLIB="$test_root/missing-libz.a"
run_build
[ "$status" -ne 0 ] || fail 'missing static zlib must fail the build script'
[ ! -f "$test_root/configure-called" ] || fail 'configure ran without static zlib'
[ ! -f "$test_root/build-called" ] || fail 'build ran without static zlib'

echo 'PASS: configure status and diagnostics, make failure, missing static zlib'

export TEST_ZLIB="$test_root/libz.a" TEST_MAKE_STATUS=0 TEST_CONVERT_STATUS=0
mkdir -p "$test_root/ffmpeg/libavutil" "$test_root/thirdparty/contrib"
echo 'new DLL' > "$test_root/ffmpeg/libavutil/avutil-lav-61.dll"
echo 'new import library' > "$test_root/ffmpeg/libavutil/avutil-lav.lib"
cat > "$test_root/bin/objdump" <<'EOF'
#!/bin/sh
echo ' DLL Name: KERNEL32.dll'
EOF
cat > "$test_root/thirdparty/contrib/cv2pdb.exe" <<'EOF'
#!/bin/sh
if [ "$TEST_CONVERT_STATUS" -ne 0 ]; then
    echo 'simulated conversion failure' >&2
    exit "$TEST_CONVERT_STATUS"
fi
cp "$2" "$3"
echo 'new PDB' > "$(dirname "$3")/${1#-p}"
EOF
chmod +x "$test_root/bin/objdump" "$test_root/thirdparty/contrib/cv2pdb.exe"

run_build
[ "$status" -eq 0 ] || fail 'successful conversion and copies must succeed'
cmp "$test_root/ffmpeg/libavutil/avutil-lav-61.dll" "$test_root/bin_x64/avutil-lav-61.dll" || fail 'new DLL not copied'

echo 'stale DLL' > "$test_root/bin_x64d/avutil-lav-61.dll"
echo 'old release DLL' > "$test_root/bin_x64/avutil-lav-61.dll"
export TEST_CONVERT_STATUS=42
run_build
[ "$status" -ne 0 ] || fail 'conversion failure must fail the build script'
grep -q 'old release DLL' "$test_root/bin_x64/avutil-lav-61.dll" || fail 'conversion failure published a stale DLL'

# Fail each copy in turn, even when all later copies would succeed.
export TEST_CONVERT_STATUS=0
real_cp=$(command -v cp)
export TEST_REAL_CP="$real_cp"
cat > "$test_root/bin/cp" <<'EOF'
#!/bin/sh
last=''
for arg do last=$arg; done
case "$TEST_COPY_FAILURE:$last" in
    dll:../bin_x64/) case "$1" in *.dll) exit 43;; esac ;;
    pdb:../bin_x64/) case "$1" in *.pdb) exit 44;; esac ;;
    release-lib:../bin_x64/lib) exit 45 ;;
    debug-lib:../bin_x64d/lib) exit 46 ;;
esac
exec "$TEST_REAL_CP" "$@"
EOF
chmod +x "$test_root/bin/cp"
for failure in dll pdb release-lib debug-lib; do
    export TEST_COPY_FAILURE="$failure"
    run_build
    [ "$status" -ne 0 ] || fail "$failure copy failure must fail the build script"
done
echo 'PASS: conversion failure rejects stale DLLs; every runtime/PDB/import-library copy failure propagates'
