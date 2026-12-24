#!/bin/bash
set -euo pipefail

cd "$(dirname "$0")/.."

python3 - <<'PY'
import re
from pathlib import Path

# RTSP 비밀번호 변수(passwd 가 들어간 이름)와, 그 값으로 만든 인증 문자열 basic 을 쓰는 줄은
# 아래 목록에 있는 것만 허용한다. basic 은 아이디:비밀번호를 base64 로 바꾼 값이라 되돌릴 수 있다.
# 로그 함수 이름을 찾아 막으면 새 출력 함수나 중간 문자열을 거친 출력을 놓친다.
# 새 줄이 정말 필요하면 비밀번호가 로그·출력으로 나가지 않는지 확인하고 목록에 더한다.
ALLOWED = {
    'main.cpp': {
        'gchar passwd[1024] = {',
        'if (aesClass->encrypt_get_passwd(path, passwd) < 0) {',
        'ret = aesClass->encrypt_change_passwd(path, NULL, DEFAULT_RTSP_PASSWD);',
        'arg->rtsp_passwd = strdup(DEFAULT_RTSP_PASSWD);',
        'arg->rtsp_passwd = strdup(passwd);',
    },
    'parser.cpp': {
        '{"", \'p\', 0, G_OPTION_ARG_STRING, &arg.rtsp_passwd,',
    },
    'rtspServerBin.cpp': {
        'gchar *basic = gst_rtsp_auth_make_basic(cmdArg.rtsp_id, cmdArg.rtsp_passwd);',
        'gst_rtsp_auth_add_basic(auth, basic, token);',
        'g_free(basic);',
    },
    'util.h': {
        'const gchar *rtsp_passwd;',
    },
}
# 암호를 풀고 바꾸는 구현과, 비밀번호를 보여 주는 것이 목적인 확인 명령
SKIPPED = {'aes.cpp', 'aes.h', 'rtspAccount.cpp'}

TOKEN = re.compile(
    r'//[^\n]*|/\*.*?\*/|"(?:\\.|[^"\\\n])*"|\'(?:\\.|[^\'\\\n])*\'', re.DOTALL)


def blank(match):
    text = match.group(0)
    if text.startswith('"'):
        return '""'
    if text.startswith("'"):
        return text
    return '\n' * text.count('\n')


def violations(name, source):
    code = TOKEN.sub(blank, source)
    allowed = ALLOWED.get(name, set())
    found, seen = [], set()
    for number, line in enumerate(code.splitlines(), 1):
        line = ' '.join(line.split())
        if not re.search(r'\b(\w*passwd\w*|basic)\b', line):
            continue
        if line in allowed:
            seen.add(line)
        else:
            found.append(f'{name}:{number}: {line}')
    return found, allowed - seen


# 검사기가 실제로 잡는지 먼저 확인한다.
for sample in (
    '__LOG(LOG_NOTICE, "pw %s", arg.rtsp_passwd);',
    '__LOG(LOG_NOTICE, "auth %s", basic);',
    'g_print("%s", passwd);',
    'url = g_strdup_printf("rtsp://%s:%s@", cmdArg.rtsp_id,\n    cmdArg.rtsp_passwd);',
):
    if not violations('sample.cpp', sample)[0]:
        raise SystemExit(f'self-test failed: not detected: {sample!r}')
if violations('sample.cpp', '// passwd\n__LOG(LOG_ERR, "Error change passwd");')[0]:
    raise SystemExit('self-test failed: comment or message text was reported')

files = sorted(p for p in Path('.').iterdir()
               if p.suffix in ('.cpp', '.h') and p.name not in SKIPPED)
missing = [name for name in ALLOWED if name not in {p.name for p in files}]
if missing:
    raise SystemExit(f'missing source files: {missing}')

problems = []
for path in files:
    found, stale = violations(path.name, path.read_text(encoding='utf-8'))
    problems += found
    problems += [f'{path.name}: allowed line no longer exists: {line}' for line in sorted(stale)]
if problems:
    raise SystemExit('RTSP password may leak:\n  ' + '\n  '.join(problems))
print(f'rtsp password source check: PASSED ({len(files)} files)')
PY
