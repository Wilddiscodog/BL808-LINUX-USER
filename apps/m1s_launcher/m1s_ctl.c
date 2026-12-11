#include "m1s_xram_ctl.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void usage(const char *prog)
{
    fprintf(stderr,
            "Usage:\n"
            "  %s wifi_get                        Read saved Wi-Fi from E907 Flash para\n"
            "  %s wifi_save <ssid> [pwd] [auto]   Save Wi-Fi to E907 Flash para (auto: 1|0, default 1)\n"
            "  %s wifi_del                        Delete saved Wi-Fi from E907 Flash para\n"
            "  %s info                            Show E907 para / OTA layout info\n"
            "  %s ota_status                      Query E907 OTA state machine\n",
            prog, prog, prog, prog, prog);
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        usage(argv[0]);
        return 1;
    }

    if (strcmp(argv[1], "wifi_get") == 0) {
        bool valid = false, auto_conn = false;
        char ssid[65] = "", pwd[65] = "";
        if (m1s_xram_wifi_get(&valid, &auto_conn, ssid, sizeof(ssid), pwd, sizeof(pwd)) != 0) {
            fprintf(stderr, "m1s_ctl: failed to query E907 para (is xram_net loaded?)\n");
            return 1;
        }
        if (!valid) {
            printf("saved=0\n");
        } else {
            printf("saved=1\nauto_connect=%d\nssid=%s\npassword=%s\n",
                   auto_conn ? 1 : 0, ssid, pwd);
        }
        return 0;
    }

    if (strcmp(argv[1], "wifi_save") == 0) {
        if (argc < 3) {
            usage(argv[0]);
            return 1;
        }
        const char *ssid = argv[2];
        const char *pwd = (argc >= 4) ? argv[3] : "";
        uint8_t auto_conn = (argc >= 5) ? (uint8_t)(atoi(argv[4]) ? 1 : 0) : 1;
        if (m1s_xram_wifi_save(ssid, pwd, auto_conn) != 0) {
            fprintf(stderr, "m1s_ctl: wifi_save failed\n");
            return 1;
        }
        printf("OK: saved SSID '%s' (auto_connect=%u) to Flash para\n", ssid, auto_conn);
        return 0;
    }

    if (strcmp(argv[1], "wifi_del") == 0) {
        if (m1s_xram_wifi_delete() != 0) {
            fprintf(stderr, "m1s_ctl: wifi_del failed\n");
            return 1;
        }
        printf("OK: deleted saved Wi-Fi from Flash para\n");
        return 0;
    }

    if (strcmp(argv[1], "info") == 0) {
        m1s_ext_info_rsp_t info;
        if (m1s_xram_get_info(&info) != 0) {
            fprintf(stderr, "m1s_ctl: info failed\n");
            return 1;
        }
        char c906_ver[32];
        m1s_get_c906_version(c906_ver, sizeof(c906_ver));
        info.fw_version[sizeof(info.fw_version) - 1] = '\0';
        printf("c906_version=%s\ne907_version=%s\npara_seq=%u\nwifi_valid=%u\nota_state=%u\nota_psram=0x%08x (%u MB)\nota_flash=0x%08x\n",
               c906_ver,
               info.fw_version[0] ? info.fw_version : "unknown",
               info.para_seq, info.wifi_valid, info.ota_state,
               info.ota_psram_base, info.ota_psram_size / (1024 * 1024),
               info.ota_flash_base);
        return 0;
    }

    if (strcmp(argv[1], "ota_status") == 0) {
        m1s_ext_ota_rsp_t st;
        if (m1s_xram_ota_status(&st) != 0) {
            fprintf(stderr, "m1s_ctl: ota_status failed\n");
            return 1;
        }
        printf("ota_state=%u progress=%u%% last_err=%u\n",
               st.ota_state, st.progress, st.last_err);
        return 0;
    }

    usage(argv[0]);
    return 1;
}
