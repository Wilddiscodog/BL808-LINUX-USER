/*
 * m0load - load the M0 (E907) WiFi firmware into PSRAM and restart the M0 core.
 *
 * Runs on C906 Linux through /dev/mem (CONFIG_STRICT_DEVMEM is not set).
 *   1. copy /lib/firmware/bl808-m0-fh.bin to PSRAM 0x53F00000
 *   2. set the M0 reset boot address (PDS_CPU_CORE_CFG14) to 0x53F00000
 *   3. hold M0 in reset, then release it so it boots from the firmware
 *
 * Register sequence follows bl_mcu_sdk_bl808 GLB_Release_CPU() /
 * PDS_Set_MCU0_Clock_Enable() and GLB_Set_CPU_Reset_Address(GLB_CORE_ID_M0).
 */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#define M0_FW_PATH          "/lib/firmware/bl808-m0-fh.bin"
#define M0_LOAD_ADDR        0x53F00000UL
#define M0_LOAD_SIZE        0x100000UL      /* 1MB window */

#define PAGE_SIZE_BYTES     0x1000UL

#define GLB_BASE            0x20000000UL
#define GLB_SWRST_CFG2      0x548UL
#define GLB_M0_CPU_RESET    (1U << 1)       /* GLB_REG_CTRL_CPU_RESET */

#define PDS_BASE            0x2000e000UL
#define PDS_CPU_CORE_CFG1   0x114UL
#define PDS_MCU1_CLK_EN     (1U << 8)       /* PDS_REG_MCU1_CLK_EN */
#define PDS_CPU_CORE_CFG14  0x148UL         /* M0 reset boot address */

static volatile uint32_t *map_reg(int fd, unsigned long phys)
{
    void *p = mmap(NULL, PAGE_SIZE_BYTES, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)phys);
    if (p == MAP_FAILED) {
        perror("mmap reg");
        return NULL;
    }
    return (volatile uint32_t *)p;
}

int main(void)
{
    int fd_fw, fd_mem, ret = 1;
    struct stat st;
    volatile uint8_t *psram = NULL;
    volatile uint32_t *glb = NULL, *pds = NULL;
    uint32_t val;

    fd_fw = open(M0_FW_PATH, O_RDONLY);
    if (fd_fw < 0) {
        fprintf(stderr, "m0load: cannot open %s: %s\n", M0_FW_PATH, strerror(errno));
        return 1;
    }
    if (fstat(fd_fw, &st) < 0 || st.st_size <= 0 || (unsigned long)st.st_size > M0_LOAD_SIZE) {
        fprintf(stderr, "m0load: invalid firmware size %ld\n", (long)st.st_size);
        goto out_fw;
    }

    fd_mem = open("/dev/mem", O_RDWR | O_SYNC);
    if (fd_mem < 0) {
        perror("m0load: open /dev/mem");
        goto out_fw;
    }

    psram = mmap(NULL, M0_LOAD_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd_mem, (off_t)M0_LOAD_ADDR);
    if (psram == MAP_FAILED) {
        perror("m0load: mmap psram");
        goto out_mem;
    }
    glb = map_reg(fd_mem, GLB_BASE);
    pds = map_reg(fd_mem, PDS_BASE);
    if (!glb || !pds) {
        goto out_mem;
    }

    /* 1. load firmware into PSRAM */
    {
        uint8_t buf[4096];
        size_t off = 0;
        ssize_t n;
        lseek(fd_fw, 0, SEEK_SET);
        while ((n = read(fd_fw, buf, sizeof(buf))) > 0) {
            memcpy((void *)(psram + off), buf, (size_t)n);
            off += (size_t)n;
        }
        if (off != (size_t)st.st_size) {
            fprintf(stderr, "m0load: short read, got %zu of %ld bytes\n", off, (long)st.st_size);
            goto out_mem;
        }
        printf("m0load: loaded %ld bytes to 0x%08lx\n", (long)st.st_size, M0_LOAD_ADDR);
    }

    /* read back the first 64 bytes of the image to make sure PSRAM is accessible */
    {
        uint8_t head[64];
        int fd_head = open(M0_FW_PATH, O_RDONLY);
        if (fd_head < 0 || read(fd_head, head, sizeof(head)) != (ssize_t)sizeof(head)) {
            fprintf(stderr, "m0load: cannot re-read firmware head\n");
            if (fd_head >= 0) close(fd_head);
            goto out_mem;
        }
        close(fd_head);
        if (memcmp((const void *)psram, head, sizeof(head)) != 0) {
            fprintf(stderr, "m0load: PSRAM readback mismatch, aborting\n");
            goto out_mem;
        }
    }

    /* 2. halt M0 properly (GLB_Halt_CPU(GLB_CORE_ID_M0)): disable clock then assert reset */
    val = pds[PDS_CPU_CORE_CFG1 / 4];
    pds[PDS_CPU_CORE_CFG1 / 4] = val & ~PDS_MCU1_CLK_EN;
    usleep(100);
    val = glb[GLB_SWRST_CFG2 / 4];
    glb[GLB_SWRST_CFG2 / 4] = val | GLB_M0_CPU_RESET;
    usleep(1000);

    /* Clear 16KB XRAM at 0x22020000 so ring pointers start clean */
    {
        volatile uint32_t *xram = mmap(NULL, 16 * 1024, PROT_READ | PROT_WRITE,
                                       MAP_SHARED, fd_mem, (off_t)0x22020000UL);
        if (xram != MAP_FAILED) {
            for (size_t i = 0; i < (16 * 1024) / 4; i++) {
                xram[i] = 0;
            }
            munmap((void *)xram, 16 * 1024);
        }
    }

    /* 3. set M0 boot address (GLB_Set_CPU_Reset_Address(GLB_CORE_ID_M0, 0x53F00000)) */
    pds[PDS_CPU_CORE_CFG14 / 4] = (uint32_t)M0_LOAD_ADDR;
    if (pds[PDS_CPU_CORE_CFG14 / 4] != (uint32_t)M0_LOAD_ADDR) {
        fprintf(stderr, "m0load: boot address readback mismatch\n");
        goto out_mem;
    }

    /* 4. release M0 (GLB_Release_CPU(GLB_CORE_ID_M0)): enable clock then clear reset */
    val = pds[PDS_CPU_CORE_CFG1 / 4];
    pds[PDS_CPU_CORE_CFG1 / 4] = val | PDS_MCU1_CLK_EN;
    usleep(100);
    val = glb[GLB_SWRST_CFG2 / 4];
    glb[GLB_SWRST_CFG2 / 4] = val & ~GLB_M0_CPU_RESET;

    printf("m0load: M0 released, boot address 0x%08lx\n", M0_LOAD_ADDR);
    ret = 0;

out_mem:
    if (psram && psram != MAP_FAILED) {
        munmap((void *)psram, M0_LOAD_SIZE);
    }
    if (glb) {
        munmap((void *)glb, PAGE_SIZE_BYTES);
    }
    if (pds) {
        munmap((void *)pds, PAGE_SIZE_BYTES);
    }
    close(fd_mem);
out_fw:
    close(fd_fw);
    return ret;
}
