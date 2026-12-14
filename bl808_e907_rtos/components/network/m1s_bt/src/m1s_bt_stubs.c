/*
 * Link stubs for Longyuan BT controller/host on FreeRTOS (no Rhino).
 * Classic link-key store uses a small RAM-backed aos_kv.
 */
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <sys/types.h>

#include <FreeRTOS.h>
#include <task.h>

#include <aos/kv.h>

/* Controller lib was built against AliOS Rhino */
void krhino_task_dyn_del(void *task)
{
    if (task) {
        vTaskDelete((TaskHandle_t)task);
    }
}

/* Host compares function pointers against these aliases used by some demos */
int gatt_attr_read_chrc(void *conn, const void *attr, void *buf, uint16_t len, uint16_t offset);
int gatt_attr_write_ccc(void *conn, const void *attr, const void *buf, uint16_t len, uint16_t offset,
                        uint8_t flags);

extern ssize_t bt_gatt_attr_read_chrc(void *conn, const void *attr, void *buf, uint16_t len,
                                     uint16_t offset);
extern ssize_t bt_gatt_attr_write_ccc(void *conn, const void *attr, const void *buf, uint16_t len,
                                      uint16_t offset, uint8_t flags);

int gatt_attr_read_chrc(void *conn, const void *attr, void *buf, uint16_t len, uint16_t offset)
{
    return (int)bt_gatt_attr_read_chrc(conn, attr, buf, len, offset);
}

int gatt_attr_write_ccc(void *conn, const void *attr, const void *buf, uint16_t len, uint16_t offset,
                        uint8_t flags)
{
    return (int)bt_gatt_attr_write_ccc(conn, attr, buf, len, offset, flags);
}

/* ---- RAM-only KV for Classic link keys (session-persistent) ---- */
#define M1S_KV_MAX_ENTRIES 4
#define M1S_KV_MAX_KEY     32
#define M1S_KV_MAX_VAL     1024

struct m1s_kv_entry {
    char key[M1S_KV_MAX_KEY];
    uint8_t val[M1S_KV_MAX_VAL];
    int len;
    uint8_t used;
};

static struct m1s_kv_entry s_kv[M1S_KV_MAX_ENTRIES];

static struct m1s_kv_entry *kv_find(const char *key, int alloc)
{
    int i;
    struct m1s_kv_entry *free_slot = NULL;

    if (!key) {
        return NULL;
    }
    for (i = 0; i < M1S_KV_MAX_ENTRIES; i++) {
        if (s_kv[i].used && strncmp(s_kv[i].key, key, M1S_KV_MAX_KEY) == 0) {
            return &s_kv[i];
        }
        if (alloc && !s_kv[i].used && !free_slot) {
            free_slot = &s_kv[i];
        }
    }
    if (alloc && free_slot) {
        memset(free_slot, 0, sizeof(*free_slot));
        strncpy(free_slot->key, key, M1S_KV_MAX_KEY - 1);
        free_slot->used = 1;
        return free_slot;
    }
    return NULL;
}

int aos_kv_get(const char *key, void *buffer, int *buffer_len)
{
    struct m1s_kv_entry *e;

    if (!key || !buffer || !buffer_len || *buffer_len <= 0) {
        return -1;
    }
    e = kv_find(key, 0);
    if (!e) {
        return -1;
    }
    if (*buffer_len < e->len) {
        return -1;
    }
    memcpy(buffer, e->val, (size_t)e->len);
    *buffer_len = e->len;
    return 0;
}

int aos_kv_set(const char *key, void *value, int len, int sync)
{
    struct m1s_kv_entry *e;

    (void)sync;
    if (!key || !value || len <= 0 || len > M1S_KV_MAX_VAL) {
        return -1;
    }
    e = kv_find(key, 1);
    if (!e) {
        return -1;
    }
    memcpy(e->val, value, (size_t)len);
    e->len = len;
    return 0;
}

int aos_kv_del(const char *key)
{
    struct m1s_kv_entry *e = kv_find(key, 0);

    if (!e) {
        return -1;
    }
    memset(e, 0, sizeof(*e));
    return 0;
}

/*
 * A2DP sink hooks expected by libbtprofile (normally provided by bt_audio_demo player).
 * No PCM/I2S path on M1s yet — accept/drop frames so Classic A2DP can still connect.
 */
static uint8_t s_sbc2pcm_handle;

int sbc2pcm_decode_init(void)
{
    return 0;
}

void *sbc2pcm_player_open(int unused, int sample_rate, int channels, int flags)
{
    (void)unused;
    (void)sample_rate;
    (void)channels;
    (void)flags;
    s_sbc2pcm_handle = 1;
    return &s_sbc2pcm_handle;
}

int sbc2pcm_player_start(void *handle)
{
    (void)handle;
    return 0;
}

int sbc2pcm_player_stop(void *handle)
{
    (void)handle;
    return 0;
}

int sbc2pcm_player_close(void *handle)
{
    (void)handle;
    s_sbc2pcm_handle = 0;
    return 0;
}

int sbc2pcm_player_write(void *handle, void *data, int len)
{
    (void)handle;
    (void)data;
    (void)len;
    return 0;
}
