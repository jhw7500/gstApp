#!/bin/bash
# 소스나 빌드 설정이 바뀌면 그것을 쓰는 오브젝트를 Makefile 이 모두 다시 만드는지 본다.
# 성공한 빌드는 오브젝트를 obj/ 로 옮기므로 늘 전부 다시 만든다. 빌드가 실패하면 오브젝트가
# 남고, 그 뒤 헤더를 고쳐 이어서 빌드할 때 빠진 의존이 있으면 옛 오브젝트가 섞인다.
# 어떤 헤더를 쓰는지는 컴파일러(g++ -MM)에게 묻는다. make -n 만 쓰므로 SDK 와 보드는 필요 없다.
# MAKEFILE 로 다른 판의 Makefile 을 넣어 비교할 수 있다.
set -eu

ROOT=$(cd "$(dirname "$0")/.." && pwd)
MAKEFILE=${MAKEFILE:-$ROOT/Makefile}
TMP_ROOT=$(mktemp -d)
trap 'rm -rf "$TMP_ROOT"' EXIT
unset MAKEFLAGS MFLAGS MAKELEVEL

cp "$ROOT"/*.cpp "$ROOT"/*.h "$ROOT/make-for-imx8" "$TMP_ROOT/"
cp "$MAKEFILE" "$TMP_ROOT/Makefile"
cd "$TMP_ROOT"
mkdir bin obj
: >.env

failures=0
checks=0
check() { # $1=설명 $2=기대 $3=실제
    checks=$((checks + 1))
    [ "$2" = "$3" ] && return 0
    failures=$((failures + 1))
    printf 'FAIL: %s\n  기대: %s\n  실제: %s\n' "$1" "$2" "$3" >&2
}

# 규칙이 만드는 오브젝트 목록은 Makefile 의 OBJS 에서 읽는다.
objs=$(make -s --no-print-directory -f Makefile -f <(printf 'print-objs:\n\t@echo $(OBJS)\n') print-objs 2>/dev/null)
read -r -a OBJECTS <<<"$objs"
if [ "${#OBJECTS[@]}" -lt 2 ]; then
    echo "FAIL: Makefile 에서 OBJS 를 읽지 못했다" >&2
    exit 1
fi

# 실패한 빌드가 남긴 상태: 오브젝트가 모두 있고 소스보다 새것이다.
touch -d '2001-01-01 10:00' ./*.cpp ./*.h Makefile make-for-imx8 .env
touch -d '2001-01-01 11:00' "${OBJECTS[@]}"

# $1 이 바뀌었다고 할 때 다시 컴파일하는 오브젝트. $1 이 비면 아무것도 바뀌지 않은 상태다.
recompiled() {
    local out
    out=$(make -n ${1:+-W "$1"} "${OBJECTS[@]}" 2>/dev/null)
    { grep -oE '[A-Za-z0-9_]+\.cpp( |$)' <<<"$out" || true; } | sed 's/\.cpp *$/.o/' | sort -u | tr '\n' ' '
}

check "바뀐 것이 없으면 다시 만들지 않는다" "" "$(recompiled '')"

declare -A users
for obj in "${OBJECTS[@]}"; do
    src=${obj%.o}.cpp
    check "$src 가 바뀌면 $obj 만 다시 만든다" "$obj " "$(recompiled "$src")"
    for dep in $(g++ -MM -MG "$src" | tr -d '\\'); do
        case "$dep" in *.h) [ -f "$dep" ] && users[$dep]+="$obj " ;; esac
    done
done
check "여러 오브젝트가 util.h 를 쓴다" yes "$([ "$(wc -w <<<"${users[util.h]:-}")" -gt 1 ] && echo yes || echo no)"

for header in "${!users[@]}"; do
    got=" $(recompiled "$header")"
    missing=
    for obj in ${users[$header]}; do
        [[ "$got" == *" $obj "* ]] || missing+="$obj "
    done
    check "$header 가 바뀌면 그것을 쓰는 오브젝트를 다시 만든다 (빠진 것)" "" "$missing"
done

all=$(printf '%s\n' "${OBJECTS[@]}" | sort -u | tr '\n' ' ')
for input in Makefile make-for-imx8 .env; do
    check "$input 가 바뀌면 모든 오브젝트를 다시 만든다" "$all" "$(recompiled "$input")"
done

if [ "$failures" -ne 0 ]; then
    echo "make deps test: $checks checks, $failures failed" >&2
    exit 1
fi
echo "make deps test: $checks checks passed"
