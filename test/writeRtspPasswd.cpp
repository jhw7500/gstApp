/* 시험용: gstApp 과 같은 코드로 비밀번호 파일을 만든다. writeRtspPasswd <파일> <비밀번호> */
#include "../aes.h"

void mylog(gint, const gchar *, ...) {}

int main(int argc, char *argv[])
{
    if (argc != 3)
        return 64;
    return AESClass::getInstance()->encrypt_change_passwd(argv[1], NULL, argv[2]) < 0;
}
