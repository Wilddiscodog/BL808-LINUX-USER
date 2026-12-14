#ifndef M1S_BT_STACK_H
#define M1S_BT_STACK_H

#ifdef __cplusplus
extern "C" {
#endif

/** Initialize on-chip BT controller + host. Safe to call once. */
int m1s_bt_stack_init(void);

/** Start connectable BLE advertising. Requires stack init. */
int m1s_bt_start_adv(void);

#if defined(CONFIG_BT_BREDR)
/** Enable Classic page/inquiry scan (connectable + discoverable). */
int m1s_bt_bredr_start(void);
#endif

/** Register ble_* / bredr_* CLI commands (requires CONFIG_BT_STACK_CLI). */
int m1s_bt_cli_init(void);

#ifdef __cplusplus
}
#endif

#endif /* M1S_BT_STACK_H */
