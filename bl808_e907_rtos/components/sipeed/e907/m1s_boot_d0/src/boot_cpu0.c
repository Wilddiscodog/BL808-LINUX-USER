#include "boot_cpu0.h"

#include <FreeRTOS.h>
#include <aos/kernel.h>
#include <aos/yloop.h>
#include <bl808_aon.h>
#include <bl808_glb.h>
#include <bl808_glb_gpio.h>
#include <bl808_pds.h>
#include <bl808_tzc_sec.h>
#include <bl_mm_clock.h>
#include <bl_mtd.h>
#include <bl_psram.h>
#include <bl_sys.h>
#include <bl_timer.h>
#include <bl_wifi.h>
#include <cli.h>
#include <core_rv32.h>
#include <getopt.h>
#include <hal_sys.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <task.h>
#include <vfs.h>

#include "l2_sram.h"

#define C906_START_ADDR (0x50100000)

static void linux_peri_init(void)
{
    /* 1. Release PDS GPIO keep for SDH pins and enable 96MHz SDH clock for Linux sdhci0 */
    uint32_t tmp_val = BL_RD_REG(PDS_BASE, PDS_CTL5);
    uint32_t tmp_val2 = BL_GET_REG_BITS_VAL(tmp_val, PDS_CR_PDS_GPIO_KEEP_EN);
    tmp_val2 &= ~(1U << 0);
    tmp_val = BL_SET_REG_BITS_VAL(tmp_val, PDS_CR_PDS_GPIO_KEEP_EN, tmp_val2);
    BL_WR_REG(PDS_BASE, PDS_CTL5, tmp_val);

    GLB_Set_SDH_CLK(1, GLB_SDH_CLK_WIFIPLL_96M, 0);
    GLB_PER_Clock_UnGate(GLB_AHB_CLOCK_SDH);
    GLB_AHB_MCU_Software_Reset(GLB_AHB_MCU_SW_SDH);

    /* 2. Mux GPIO0-5 to SDH (matching low_load_bl808_m0 pinmux_config.h) */
    GLB_GPIO_Cfg_Type sdh_cfg = {
        .gpioMode = GPIO_MODE_AF,
        .pullType = GPIO_PULL_UP,
        .drive = 1,
        .smtCtrl = 1,
        .gpioFun = GPIO_FUN_SDH,
    };
    for (uint8_t pin = GLB_GPIO_PIN_0; pin <= GLB_GPIO_PIN_5; pin++) {
        sdh_cfg.gpioPin = pin;
        GLB_GPIO_Init(&sdh_cfg);
    }

    /* 3. Ensure MIPIPLL (1500MHz) is powered on for Linux DPI RGB565 LCD */
    GLB_Config_MIPI_PLL(GLB_XTAL_40M, mipiPllCfg_1500M);
}

void mm_clk_config(void)
{
    /* Raise DCDC11 to 1.20V (sel=12: 0.900+12*0.025) before 480MHz.
     * Direct AON_DCDC_TOP_0 write — AON_Set_DCDC11_Top_Vout is not linked in this image. */
    {
        uint32_t tmpVal = BL_RD_REG(AON_BASE, AON_DCDC_TOP_0);
        tmpVal = BL_SET_REG_BITS_VAL(tmpVal, AON_DCDC11_VOUT_SEL_AON, AON_DCDC_LEVEL_1P200V);
        BL_WR_REG(AON_BASE, AON_DCDC_TOP_0, tmpVal);
    }

    /* Configure CPUPLL to 480MHz; mux still uses the CPUPLL_400M tap
     * (fixed divider name) which yields 480M when VCO is 480M. */
    GLB_Config_CPU_PLL(GLB_XTAL_40M, cpuPllCfg_480M);
    bl_mm_xclk_config(XCLK_XTAL);                /*xclk select XTAL*/
    bl_mm_bclk_config(BCLK_MUXPLL_160M);         /*bclk1x select 160M*/
    bl_mm_cpu_root_clk_config(CPU_ROOT_CLK_PLL); /*cpu root clk select PLL*/
    bl_mm_cpu_clk_config(CPU_CLK_MUXPLL_400M);   /*cpu pll select 480M via 400M tap*/
    bl_mm_uart_clk_config(UART_CLK_XCLK1);       /*uart select xclk and xclk select XTAL*/
    bl_mm_i2c_clk_config(I2C_CLK_XCLK);          /*i2c select xclk and xclk select XTAL*/
    GLB_Set_DSP_System_CLK(GLB_DSP_SYS_CLK_CPUPLL_400M);
}

int check_key_press(void)
{
    GLB_GPIO_Cfg_Type cfg;
    cfg.drive = 0;
    cfg.smtCtrl = 1;
    cfg.gpioFun = GPIO_FUN_GPIO;
    cfg.gpioMode = GPIO_MODE_INPUT;
    cfg.pullType = GPIO_PULL_UP;
    cfg.gpioPin = 22;
    GLB_GPIO_Input_Enable(cfg.gpioPin);
    GLB_GPIO_Init(&cfg);

    cfg.gpioPin = 23;
    GLB_GPIO_Input_Enable(cfg.gpioPin);
    GLB_GPIO_Init(&cfg);

    if (!GLB_GPIO_Read(22) && !GLB_GPIO_Read(23)) {
        return 1;
    }
    return 0;
}

void c906_bringup(uint32_t start_addr)
{
    (void)start_addr;
    {
        bl_mtd_handle_t handle_d0fw;
        bl_mtd_info_t info;
        int ret = -1;

        if ((ret = bl_mtd_open("D0FW", &handle_d0fw, BL_MTD_OPEN_FLAG_BUSADDR))) {
            printf("[EF] [PART] [XIP] error when get D0FW partition %d\r\n", ret);
            return;
        }
        memset(&info, 0, sizeof(info));
        bl_mtd_info(handle_d0fw, &info);
        if (0 == info.xip_addr) {
            printf("D0FW has no XIP-Addr\r\n");
            bl_mtd_close(handle_d0fw);
            return;
        }

        /* Skip 4KB BFNP BootHeader if present, copy D0 low_load to PSRAM 0x53000000
         * so it runs at a fixed address regardless of FW A/B slot or D0FW Flash offset. */
        uint32_t src_addr = (uint32_t)info.xip_addr;
        uint32_t copy_len = (uint32_t)info.size;
        if (*(volatile uint32_t *)src_addr == 0x504E4642U) { /* "BFNP" */
            src_addr += 0x1000;
            if (copy_len > 0x1000) copy_len -= 0x1000;
        }
        if (copy_len > 0x20000) copy_len = 0x20000;
        const uint32_t entry_addr = 0x53000000U;
        memcpy((void *)entry_addr, (const void *)src_addr, copy_len);
        csi_dcache_clean_range((uint32_t *)entry_addr, (int32_t)copy_len);
        printf("D0FW xip:%#lx -> psram:%#lx size:%#lx first_word:%#lx\r\n",
               src_addr, entry_addr, copy_len, *(volatile uint32_t *)entry_addr);
        bl_mtd_close(handle_d0fw);

        /* Ensure GPIO40/41 are muxed to MM UART3 (func 21) for C906 console */
        {
            GLB_GPIO_Cfg_Type u3 = {
                .gpioMode = GPIO_MODE_AF,
                .pullType = GPIO_PULL_UP,
                .drive = 1,
                .smtCtrl = 1,
                .gpioFun = GPIO_FUN_UART3,
            };
            u3.gpioPin = GLB_GPIO_PIN_40;
            GLB_GPIO_Init(&u3);
            u3.gpioPin = GLB_GPIO_PIN_41;
            GLB_GPIO_Init(&u3);
        }

        /* Ensure C906 has unrestricted access to all 64MB UHS PSRAM */
        Tzc_Sec_PSRAMA_Access_Release();

        /* Initialize SDH (96MHz + GPIO0-5) and MIPIPLL required by C906 Linux */
        linux_peri_init();

        /* boot c906 */
        hal_enable_cpu0();
        hal_halt_cpu0();
        mm_clk_config();
        l2_sram_vram_config();
        bl_mtimer_c906_clock_init();
        printf("C906 boot @%lums VRAM_CTRL=%#lx UHS_PHY00=%#lx PHY08=%#lx PHY28=%#lx PHY30=%#lx\r\n",
               bl_timer_now_us() / 1000,
               *(volatile uint32_t *)0x30000050,
               *(volatile uint32_t *)0x3000F100,
               *(volatile uint32_t *)0x3000F108,
               *(volatile uint32_t *)0x3000F128,
               *(volatile uint32_t *)0x3000F130);
        hal_boot_cpu0(entry_addr);
        bl_mm_clk_dump();
    }
}

static void c906_bringup_entry(void *arg)
{
    c906_bringup(C906_START_ADDR);

    vTaskDelete(NULL);
}

static void cmd_halt_cpu0(char *buf, int len, int argc, char **argv) { hal_halt_cpu0(); }

static void cmd_release_cpu0(char *buf, int len, int argc, char **argv) { hal_release_cpu0(); }

static void sipeed_bl_sys_enabe_jtag(int cpuid)
{
    GLB_GPIO_Cfg_Type gpio_cfg;

    gpio_cfg.drive = 0;
    gpio_cfg.smtCtrl = 1;
    gpio_cfg.pullType = GPIO_PULL_NONE;

    gpio_cfg.gpioMode = GPIO_MODE_AF;
    switch (cpuid) {
        case 0: {
            gpio_cfg.gpioFun = GPIO_FUN_JTAG_M0;
            puts("Enable CPU0 (M0/E907) on PIN0/PIN1/PIN2/PIN3(TCK/TDI/TMS/TDO)\r\n");
        } break;
        case 1: {
            gpio_cfg.gpioFun = GPIO_FUN_JTAG_D0;
            puts("Enable CPU1 (D0/C906) on PIN0/PIN1/PIN2/PIN3(TCK/TDI/TMS/TDO)\r\n");
        } break;
        default: {
        } break;
    }
    gpio_cfg.gpioPin = GLB_GPIO_PIN_0;
    GLB_GPIO_Init(&gpio_cfg);

    gpio_cfg.gpioPin = GLB_GPIO_PIN_1;
    GLB_GPIO_Init(&gpio_cfg);

    gpio_cfg.gpioPin = GLB_GPIO_PIN_2;
    GLB_GPIO_Init(&gpio_cfg);

    gpio_cfg.gpioPin = GLB_GPIO_PIN_3;
    GLB_GPIO_Init(&gpio_cfg);
}

static void cmd_jtag_cpu0(char *buf, int len, int argc, char **argv) { sipeed_bl_sys_enabe_jtag(1); }

static void cmd_jtag_m0(char *buf, int len, int argc, char **argv) { sipeed_bl_sys_enabe_jtag(0); }

static void cmd_c906_bringup(char *buf, int len, int argc, char **argv)
{
    xTaskCreate(c906_bringup_entry, (char *)"bootc906", 2048, NULL, 10, NULL);
}

const static struct cli_command cmds_user[] STATIC_CLI_CMD_ATTRIBUTE = {
    {"halt_cpu0", "cpu0 halt", cmd_halt_cpu0},
    {"jtag_cpu0", "cpu0 jtag", cmd_jtag_cpu0},
    {"release_cpu0", "cpu0 release", cmd_release_cpu0},
    {"c906", "setup c906", cmd_c906_bringup},
    {"jtag_m0", "cpu m0 jtag", cmd_jtag_m0},
};

int boot_cpu0_cli_init(void)
{
    // static command(s) do NOT need to call aos_cli_register_command(s) to register.
    // However, calling aos_cli_register_command(s) here is OK but is of no effect as cmds_user are included in cmds
    // list.
    // XXX NOTE: Calling this *empty* function is necessary to make cmds_user in this file to be kept in the final link.
    // return aos_cli_register_commands(cmds_user, sizeof(cmds_user)/sizeof(cmds_user[0]));
    return 0;
}
