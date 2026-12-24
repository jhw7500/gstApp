#!/bin/bash
# update_bin.sh 가 기록할 커밋의 소스로 만들지 않은 gstApp 를 복사 전에 막는지 본다.
# 가짜 소스 저장소와 가짜 pim-package 트리에서 실제 스크립트를 실행한다. SDK 와 보드는 필요 없다.
# UPDATE_BIN 으로 다른 판의 스크립트를 넣어 비교할 수 있다.
set -eu

ROOT=$(cd "$(dirname "$0")/.." && pwd)
SCRIPT=${UPDATE_BIN:-$ROOT/update_bin.sh}
TMP_ROOT=$(mktemp -d)
trap 'rm -rf "$TMP_ROOT"' EXIT
# git 훅이나 rebase --exec 안에서 돌면 GIT_DIR 등이 실제 저장소를 가리킨다. 지우지 않으면
# 아래 커밋이 그 저장소에 들어간다.
while IFS= read -r var; do
    unset "$var"
done < <(git rev-parse --local-env-vars)
export GIT_CONFIG_GLOBAL=/dev/null GIT_CONFIG_SYSTEM=/dev/null
unset PIM_PACKAGE_DIR

ARTIFACT=bin/gstApp
DEST_REL=dist/pim/usr/local/bin/gstApp
REBUILD="./make-for-imx8 clean && ./make-for-imx8 -j4"
SRC=main.cpp
HDR=util.h
INPUTS=("$SRC" "$HDR" videoBin.cpp videoBin.h Makefile make-for-imx8)
UNRELATED=(AGENTS.md rtspAccount.cpp test/test_util.cpp)

failures=0
checks=0
REPO=
PIM=

# 파일 시각은 직접 정한다. 실행 속도에 기대면 순서가 우연히 맞을 수 있다.
at() { touch -d "2001-01-01 $1" "${@:2}"; }

commit() {
    git -C "$REPO" add -A
    git -C "$REPO" -c user.name=test -c user.email=test@example.invalid commit -q -m "$1"
}

edit() { # $1=시각 $2...=파일. 한 줄 더하고 시각을 정한다
    local f
    for f in "${@:2}"; do
        echo '# edited' >>"$REPO/$f"
        at "$1" "$REPO/$f"
    done
}

build() { # $1=시각 $2=내용
    echo "$2" >"$REPO/$ARTIFACT"
    at "$1" "$REPO/$ARTIFACT"
}

record() { # 매니페스트에 내용이 $1 인 산출물의 sha256 을 적어 둔다
    printf '{\n  "binaries": [\n    {\n      "path": "%s",\n      "sha256": "%s"\n    }\n  ]\n}\n' \
        "$DEST_REL" "$(echo "$1" | sha256sum | cut -d' ' -f1)" >"$PIM/.github/binary-manifest.json"
}

# 10:00 에 소스를 커밋하고 11:00 에 빌드한 상태. 배포 트리에는 옛 산출물이 있다.
setup() {
    local f
    REPO="$TMP_ROOT/$1/repo"
    PIM="$TMP_ROOT/$1/pim"
    mkdir -p "$REPO" "$PIM/$(dirname "$DEST_REL")" "$PIM/.github" "$PIM/tools"
    cp "$SCRIPT" "$REPO/update_bin.sh"
    printf '%s\n' 'bin/*' >"$REPO/.gitignore"
    for f in "${INPUTS[@]}" "${UNRELATED[@]}" "$ARTIFACT"; do
        mkdir -p "$(dirname "$REPO/$f")"
        echo "$f" >"$REPO/$f"
    done
    git -C "$REPO" init -q
    commit base
    for f in "${INPUTS[@]}" "${UNRELATED[@]}"; do at 10:00 "$REPO/$f"; done
    build 11:00 new
    echo old >"$PIM/$DEST_REL"
    record old
    cat >"$PIM/tools/verify_binaries.py" <<'PY'
import pathlib, sys
pathlib.Path(__file__).with_name("called").write_text(" ".join(sys.argv[1:]))
PY
}

run() {
    rc=0
    out=$(bash "$REPO/update_bin.sh" --pim-dir "$PIM" "$@" 2>&1) || rc=$?
    called=$(cat "$PIM/tools/called" 2>/dev/null || true)
    dest=$(cat "$PIM/$DEST_REL")
    head=$(git -C "$REPO" rev-parse --short=7 HEAD 2>/dev/null || true)
}

check() { # $1=이름 $2=기대 $3=실제
    checks=$((checks + 1))
    if [ "$2" != "$3" ]; then
        failures=$((failures + 1))
        echo "FAIL: $1: 기대 [$2] 실제 [$3]" >&2
        printf '%s\n' "$out" | sed 's/^/    | /' >&2
    fi
}

says() { # 출력에 $2 가 있다
    case "$out" in
        *"$2"*) check "$1" 있음 있음 ;;
        *) check "$1: '$2'" 있음 없음 ;;
    esac
}

deployed() { # 복사하고 HEAD 를 기록했다
    check "$1: 종료 코드" 0 "$rc"
    check "$1: 복사" new "$dest"
    check "$1: 기록" "--update $DEST_REL --set-commit $head" "$called"
}

stopped() { # 아무것도 바꾸지 않고 $2 를 이유로 대며 멈췄다
    check "$1: 종료 코드" 1 "$rc"
    check "$1: 배포 트리 그대로" old "$dest"
    check "$1: 매니페스트 도구 호출 없음" "" "$called"
    says "$1: 이유" "$2"
}

DIRTY="커밋하지 않은 변경이 있다"

# --- 통과해야 하는 것 ---------------------------------------------------------
setup built-from-head
run
deployed "HEAD 에서 빌드"

setup built-then-committed
edit 10:30 "$SRC"
commit change
run
deployed "빌드한 뒤 그 소스를 커밋"

setup unrelated-commit
edit 12:00 "${UNRELATED[@]}"
commit unrelated
run
deployed "빌드 뒤 산출물과 무관한 파일만 커밋"

setup unrelated-dirty
edit 12:00 "${UNRELATED[@]}"
echo swap >"$REPO/$(dirname "$SRC")/.$(basename "$SRC").swp" # 편집기가 열어 둔 파일
run
deployed "산출물과 무관한 파일만 미커밋"
says "산출물과 무관한 파일만 미커밋: 경고" "경고: 작업트리가 깨끗하지 않다"

# --- 멈춰야 하는 것 -----------------------------------------------------------
n=0
for f in "${INPUTS[@]}"; do
    n=$((n + 1)) # 파일 이름을 폴더에 넣으면 출력된 경로가 이유 검사를 통과시킨다
    setup "stale-$n"
    edit 12:00 "$f"
    commit later
    run
    stopped "빌드 뒤 $f 를 고쳐 커밋" "빌드 산출물이 $f 보다 새것이 아니다"
    says "빌드 뒤 $f 를 고쳐 커밋: 안내" "다시 빌드한다: $REBUILD "

    setup "dirty-$n"
    edit 10:30 "$f"
    run
    stopped "커밋하지 않은 $f 로 빌드" "$DIRTY"
    says "커밋하지 않은 $f 로 빌드: 파일" " M $f"
done

setup same-time
at 11:00 "$REPO/$SRC"
run
stopped "소스와 산출물의 시각이 같음" "$SRC 보다 새것이 아니다"

setup branch-round-trip
git -C "$REPO" checkout -q -b other
edit 10:30 "$SRC"
commit other
build 11:00 new
git -C "$REPO" checkout -q -
run
stopped "다른 브랜치에서 빌드하고 돌아옴" "$SRC 보다 새것이 아니다"

NEW_HDR="$(dirname "$HDR")/추가.h"
NEW_HDR=${NEW_HDR#./}
setup untracked-header
echo '#define N 1' >"$REPO/$NEW_HDR"
at 10:30 "$REPO/$NEW_HDR"
git -C "$REPO" config status.showUntrackedFiles no
run
stopped "추적하지 않는 헤더" "$DIRTY"
says "추적하지 않는 헤더: 파일" "?? $NEW_HDR"

for name in '정책.h' 'a"b.h'; do # git 이 따옴표나 8진수로 바꿔 적는 이름
    n=$((n + 1))
    setup "quoted-name-$n"
    echo '#define K 1' >"$REPO/$(dirname "$HDR")/$name"
    at 12:00 "$REPO/$(dirname "$HDR")/$name"
    commit later
    run
    stopped "빌드 뒤 $name 을 커밋" "$name 보다 새것이 아니다"
done

setup deleted-header
rm "$REPO/$HDR"
run
stopped "지운 헤더" "$DIRTY"

setup no-sources
git -C "$REPO" rm -q -- "${INPUTS[@]}"
commit empty
run
stopped "빌드 소스가 없는 커밋" "추적하는 빌드 소스가 없다"

setup no-git
rm -rf "$REPO/.git"
export GIT_CEILING_DIRECTORIES="$TMP_ROOT"
run
unset GIT_CEILING_DIRECTORIES
stopped "git 저장소가 아님" "git 상태를 읽지 못해"

setup copied-without-manifest
edit 10:30 "$SRC"
run --no-manifest
check "--no-manifest 로 복사한 뒤: 복사" new "$dest"
run
check "--no-manifest 로 복사한 뒤 다시 실행: 종료 코드" 1 "$rc"
check "--no-manifest 로 복사한 뒤 다시 실행: 기록 없음" "" "$called"
commit wip
run
deployed "--no-manifest 로 복사하고 소스를 커밋한 뒤"

# 기록된 산출물이라도 배포 트리의 파일이 다르면 HEAD 를 새로 적으므로 확인한다.
setup recorded-but-not-deployed
record new
edit 12:00 "$SRC"
commit later
run
stopped "기록은 있으나 배포 트리의 파일이 다름" "$SRC 보다 새것이 아니다"

# --- 그대로여야 하는 것 -------------------------------------------------------
setup same-binary
echo new >"$PIM/$DEST_REL"
record new
edit 12:00 "$SRC"
commit later
run
check "배포하고 기록한 산출물: 종료 코드" 0 "$rc"
check "배포하고 기록한 산출물: 출처 커밋은 그대로" "--update $DEST_REL" "$called"

setup no-manifest
edit 12:00 "$SRC"
run --no-manifest
check "--no-manifest: 종료 코드" 0 "$rc"
check "--no-manifest: 복사" new "$dest"
check "--no-manifest: 기록 없음" "" "$called"

if [ "$failures" -ne 0 ]; then
    echo "FAIL: update_bin 출처 확인 $failures/$checks 실패" >&2
    exit 1
fi
echo "PASS: update_bin 출처 확인 $checks checks"
