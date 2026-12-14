#include <stdio.h>
#include <string.h>

#include <FreeRTOS.h>
#include <task.h>

#include <bl808_glb.h>

#include <bluetooth.h>
#include <hci_driver.h>

#include "ble_lib_api.h"
#include "m1s_bt_stack.h"

#if defined(CONFIG_BT_STACK_CLI)
extern int ble_cli_register(void);
#if defined(CONFIG_BT_BREDR)
extern int bredr_cli_register(void);
#endif
#endif

static volatile int s_bt_ready;
static uint8_t s_bt_inited;
static uint8_t s_bt_adv;
#if defined(CONFIG_BT_BREDR)
static uint8_t s_br_visible;
#endif

static void bt_ready_cb(int err)
{
    printf("[BT] bt_enable ready, err=%d\r\n", err);
    s_bt_ready = (err == 0) ? 1 : -1;
}

int m1s_bt_stack_init(void)
{
    int wait;

    if (s_bt_inited) {
        puts("[BT] stack already inited\r\n");
        return 0;
    }

    s_bt_ready = 0;
    puts("[BT] controller init...\r\n");
    /* Match Longyuan EM map (EM32KB) and clear BTDM before fw bring-up */
    GLB_Set_EM_Sel(GLB_WRAM128KB_EM32KB);
    GLB_AHB_MCU_Software_Reset(GLB_AHB_MCU_SW_BTDM);
    vTaskDelay(pdMS_TO_TICKS(2));
    /* Priority for controller task; keep below timer (max-1) */
    btble_controller_init(configMAX_PRIORITIES - 2);

    puts("[BT] hci_driver_init...\r\n");
    hci_driver_init();

    puts("[BT] bt_enable...\r\n");
    if (bt_enable(bt_ready_cb) != 0) {
        puts("[BT] bt_enable failed\r\n");
        return -1;
    }

    for (wait = 0; wait < 5000 && s_bt_ready == 0; wait++) {
        vTaskDelay(pdMS_TO_TICKS(1));
    }

    if (s_bt_ready != 1) {
        printf("[BT] enable timeout/fail (ready=%d)\r\n", s_bt_ready);
        return -1;
    }

#if defined(CONFIG_BT_BREDR)
    bt_set_name("M1s-BT");
#else
    bt_set_name("M1s-BLE");
#endif
    s_bt_inited = 1;
    puts("[BT] stack init OK\r\n");
    return 0;
}

int m1s_bt_start_adv(void)
{
    struct bt_le_adv_param param = {0};
#if defined(CONFIG_BT_BREDR)
    /* Dual-mode: do not claim "BR/EDR not supported" in AD flags */
    static uint8_t flags = BT_LE_AD_GENERAL;
    static const uint8_t name[] = {'M', '1', 's', '-', 'B', 'T'};
#else
    static uint8_t flags = BT_LE_AD_NO_BREDR | BT_LE_AD_GENERAL;
    static const uint8_t name[] = {'M', '1', 's', '-', 'B', 'L', 'E'};
#endif
    static const struct bt_data ad[] = {
        BT_DATA(BT_DATA_FLAGS, &flags, 1),
        BT_DATA(BT_DATA_NAME_COMPLETE, name, sizeof(name)),
    };
    int err;

    if (!s_bt_inited) {
        puts("[BT] start_adv: stack not inited\r\n");
        return -1;
    }
    if (s_bt_adv) {
        puts("[BT] adv already on\r\n");
        return 0;
    }

    param.id = 0;
    param.interval_min = 0x00A0;
    param.interval_max = 0x00A0;
    param.options = BT_LE_ADV_OPT_CONNECTABLE | BT_LE_ADV_OPT_USE_NAME | BT_LE_ADV_OPT_ONE_TIME;

    err = bt_le_adv_start(&param, ad, ARRAY_SIZE(ad), NULL, 0);
    if (err) {
        printf("[BT] adv start fail err=%d\r\n", err);
        return err;
    }
    s_bt_adv = 1;
#if defined(CONFIG_BT_BREDR)
    puts("[BT] advertising as M1s-BT (LE)\r\n");
#else
    puts("[BT] advertising as M1s-BLE\r\n");
#endif
    return 0;
}

#if defined(CONFIG_BT_BREDR)
int m1s_bt_bredr_start(void)
{
    int err;

    if (!s_bt_inited) {
        puts("[BT] bredr_start: stack not inited\r\n");
        return -1;
    }
    if (s_br_visible) {
        puts("[BT] BR already connectable/discoverable\r\n");
        return 0;
    }

    err = bt_br_set_connectable(true);
    if (err) {
        printf("[BT] br connectable fail err=%d\r\n", err);
        return err;
    }
    err = bt_br_set_discoverable(true);
    if (err) {
        printf("[BT] br discoverable fail err=%d\r\n", err);
        return err;
    }
    s_br_visible = 1;
    puts("[BT] BR/EDR connectable+discoverable as M1s-BT\r\n");
    return 0;
}
#endif

int m1s_bt_cli_init(void)
{
#if defined(CONFIG_BT_STACK_CLI)
    int ret = ble_cli_register();
#if defined(CONFIG_BT_BREDR)
    if (ret == 0) {
        ret = bredr_cli_register();
    }
#endif
    return ret;
#else
    return 0;
#endif
}
