#ifndef WIFI_MGR_H
#define WIFI_MGR_H

#include <stdbool.h>
#include <stddef.h>

#define WIFI_MAX_APS 32

typedef struct {
    char ssid[65];
    int  rssi;
    int  channel;
    char auth[24];
    bool is_open;
} wifi_ap_t;

typedef enum {
    WIFI_STATE_IDLE = 0,
    WIFI_STATE_SCANNING,
    WIFI_STATE_CONNECTING,
    WIFI_STATE_CONNECTED,
    WIFI_STATE_ERROR,
} wifi_state_t;

typedef struct {
    wifi_state_t state;
    char connected_ssid[65];
    char ip_addr[32];
    char status_msg[128];
    wifi_ap_t aps[WIFI_MAX_APS];
    int ap_count;
    unsigned int version; /* Incremented whenever state/results change */
} wifi_status_t;

void wifi_mgr_init(void);
void wifi_mgr_start_scan(void);
void wifi_mgr_connect(const char *ssid, const char *password);
void wifi_mgr_disconnect(void);
void wifi_mgr_forget(void);
void wifi_mgr_get_status(wifi_status_t *out);
bool wifi_mgr_get_saved(char *ssid, size_t ssid_len, char *pwd, size_t pwd_len);

#endif /* WIFI_MGR_H */
