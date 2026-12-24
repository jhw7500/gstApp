/* rtspAccount: 보드에 저장된 RTSP 아이디와 비밀번호를 보여 준다. root 만 쓸 수 있다.
 *
 * gstApp 은 비밀번호를 로그에 남기지 않으므로, 확인이 필요할 때 이 명령을 쓴다.
 * gstApp 의 옵션으로 두지 않은 이유: 카메라 스크립트가 pgrep -x gstApp 으로 카메라 앱이
 * 떠 있는지 판단하므로, 같은 이름의 프로세스가 잠깐이라도 뜨면 앱 기동을 건너뛸 수 있다.
 *
 *   rtspAccount [비밀번호 파일 [실행 설정 JSON]]
 */
#include "aes.h"
#include "parser.h"

#include <errno.h>
#include <string.h>
#include <unistd.h>

/* aes.cpp 의 로그는 여기서 필요 없다. */
void mylog(gint, const gchar *, ...) {}

/* gstApp 의 parser 와 같은 규칙: VHL_CAM.id 가 문자열이면 그 값, 아니면 기본 아이디. */
static const char *rtsp_id(json_object *root)
{
    json_object *cam = NULL, *id = NULL;
    if (json_object_is_type(root, json_type_object) &&
        json_object_object_get_ex(root, JSON_CAM_OBJ_NAME, &cam) &&
        json_object_is_type(cam, json_type_object) &&
        json_object_object_get_ex(cam, "id", &id) &&
        json_object_is_type(id, json_type_string))
        return json_object_get_string(id);
    return DEFAULT_RTSP_ID;
}

static bool printable(const char *text)
{
    if (*text == '\0')
        return false;
    for (; *text != '\0'; text++)
        if ((unsigned char)*text < 0x20 || *text == 0x7f)
            return false;
    return true;
}

int main(int argc, char *argv[])
{
    if (argc > 3 || (argc > 1 && argv[1][0] == '-')) {
        fprintf(stderr, "usage: rtspAccount [password-file [runtime-json]]\n");
        return 64;
    }
    if (geteuid() != 0) {
        fprintf(stderr, "rtspAccount: must be run as root\n");
        return 1;
    }

    const char *passwd_path = argc > 1 ? argv[1] : DEFAULT_PASSWD_PATH;
    const char *json_path = argc > 2 ? argv[2] : PIM_RUNTIME_JSON_FILE;

    char passwd[1024] = {0};
    int ret = AESClass::getInstance()->encrypt_get_passwd(passwd_path, passwd);
    if (ret < 0) {
        fprintf(stderr, "rtspAccount: cannot read %s: %s\n", passwd_path, strerror(-ret));
        return 2;
    }
    if (!printable(passwd)) {
        fprintf(stderr, "rtspAccount: %s does not hold a readable password\n", passwd_path);
        return 2;
    }

    json_object *root = json_object_from_file(json_path);
    if (root == NULL)
        fprintf(stderr, "rtspAccount: cannot read %s, showing the default id\n", json_path);
    printf("id: %s\npassword: %s\n", rtsp_id(root), passwd);
    json_object_put(root);
    return 0;
}
