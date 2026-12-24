#!/bin/bash
# rtspAccount 가 gstApp 이 쓰는 값을 그대로 보여 주고, 파일을 만들거나 바꾸지 않는지 본다.
# 보드는 필요 없다. Yocto SDK, qemu-aarch64, unshare -r(root 로 실행한 경우)이 필요하다.
set -euo pipefail

cd "$(dirname "$0")/.."

SDK_LOC=${SDK_LOC:-/shared/fsl-imx-xwayland/5.10-hardknott}
SDK_NAME=${SDK_NAME:-cortexa53-crypto-poky-linux}
export SDK_LOC SDK_NAME
QEMU=${QEMU:-qemu-aarch64}
SYSROOT="${SDK_LOC}/sysroots/${SDK_NAME}"

command -v "$QEMU" >/dev/null 2>&1 || { echo "missing QEMU runner: $QEMU" >&2; exit 1; }
[ "$(unshare -r id -u)" = 0 ] || { echo "unshare -r is required" >&2; exit 1; }

./make-for-imx8 bin/rtspAccount bin/writeRtspPasswd

T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT
checks=0
failures=0

check() { # check <설명> <기대값> <실제값>
    checks=$((checks + 1))
    [ "$2" = "$3" ] && return 0
    failures=$((failures + 1))
    printf 'FAIL %s\n  want: %q\n  got:  %q\n' "$1" "$2" "$3" >&2
}

run() { # run <인자...>: root 로 실행하고 rc, out, err 에 담는다
    rc=0
    unshare -r "$QEMU" -L "$SYSROOT" bin/rtspAccount "$@" >"$T/out" 2>"$T/err" || rc=$?
    out=$(tr '\n' '|' <"$T/out")
    err=$(tr '\n' '|' <"$T/err")
}

write_passwd() { rm -f "$T/passwd"; "$QEMU" -L "$SYSROOT" bin/writeRtspPasswd "$T/passwd" "$1"; }

echo '{"VHL_CAM":{"id":"viewer"}}' >"$T/runtime.json"

for pw in user 0123456789abcdef longer-than-sixteen-characters; do
    write_passwd "$pw"
    before=$(sha256sum <"$T/passwd")
    run "$T/passwd" "$T/runtime.json"
    check "shows $pw" "0 id: viewer|password: $pw|" "$rc $out"
    check "leaves the file alone ($pw)" "$before" "$(sha256sum <"$T/passwd")"
done

# 아이디 설정이 없으면 gstApp 처럼 기본 아이디를 쓴다.
write_passwd sample01
echo '{"VHL_CAM":{}}' >"$T/no-id.json"
run "$T/passwd" "$T/no-id.json"
check "default id" "0 id: user|password: sample01|" "$rc $out"

# 실행 설정을 읽을 수 없으면 비밀번호는 보여 주되 아이디가 추측임을 알린다.
run "$T/passwd" "$T/absent.json"
check "no runtime config" "0 id: user|password: sample01|" "$rc $out"
check "no runtime config is reported" 1 "$(grep -c 'absent.json' "$T/err")"

# 비밀번호 파일이 없을 때 gstApp 은 만들지만 이 명령은 만들지 않는다.
run "$T/absent" "$T/runtime.json"
check "missing file" "2 " "$rc $out"
check "missing file is not created" no "$([ -e "$T/absent" ] && echo yes || echo no)"

: >"$T/empty"
run "$T/empty" "$T/runtime.json"
check "empty file" "2 " "$rc $out"

head -c 16 /dev/zero >"$T/damaged"
run "$T/damaged" "$T/runtime.json"
check "damaged file" "2 " "$rc $out"

# 읽기 버퍼(1024바이트)보다 짧은 파일과 같은 오류로 끝나야 하고, 강제 종료되면 안 된다.
for size in 1023 1024 4096; do
    head -c "$size" /dev/zero | tr '\0' A >"$T/large"
    run "$T/large" "$T/runtime.json"
    check "damaged file of $size bytes" \
        "2 rtspAccount: $T/large does not hold a readable password|" "$rc $out$err"
done

run --help
check "options are refused" "64 " "$rc $out"

# root 가 아니면 파일을 읽을 수 있어도 보여 주지 않는다.
write_passwd sample01
rc=0
"$QEMU" -L "$SYSROOT" bin/rtspAccount "$T/passwd" "$T/runtime.json" >"$T/out" 2>"$T/err" || rc=$?
check "not root" "1 " "$rc $(cat "$T/out")"

printf 'rtsp account test: %d checks, %d failures -> ' "$checks" "$failures"
[ "$failures" -eq 0 ] && echo PASSED || { echo FAILED; exit 1; }
