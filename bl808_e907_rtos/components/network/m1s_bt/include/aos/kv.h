#ifndef AOS_KV_H
#define AOS_KV_H

#ifdef __cplusplus
extern "C" {
#endif

/** Minimal aos_kv API used by Classic link-key store (RAM-backed on M1s). */
int aos_kv_get(const char *key, void *buffer, int *buffer_len);
int aos_kv_set(const char *key, void *value, int len, int sync);
int aos_kv_del(const char *key);

#ifdef __cplusplus
}
#endif

#endif /* AOS_KV_H */
