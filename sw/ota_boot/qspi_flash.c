/*
 * QSPI NOR flash access in I/O mode. See qspi_flash.h.
 *
 * Follows the sequence of AMD's xqspips_flash_polled_example.c: force slave
 * select + manual start, prescaler 8 (25 MHz from the 200 MHz QSPI reference
 * clock), one PolledTransfer per flash command.
 */
#include <string.h>

#include "xparameters.h"
#include "xqspips.h"

#include "qspi_flash.h"

#define CMD_WREN        0x06
#define CMD_RDSR        0x05
#define CMD_RDID        0x9F
#define CMD_READ        0x03
#define CMD_PP          0x02
#define CMD_SE          0xD8    /* 64 KB (or 256 KB) sector erase */

#define SR_WIP          0x01

#define PAGE_SIZE       256
#define READ_CHUNK      256     /* the FSBL has only ~9 KB of OCM to spare */
#define OVERHEAD        4       /* command + 3 address bytes */

/* Limits before giving up. Page program takes well under 1 ms; a 256 KB
 * erase up to ~2.6 s on an S25FL-S (I believe). Busy polls take a few
 * microseconds each; a wait hook that sleeps takes one FreeRTOS tick (10 ms). */
#define PROGRAM_POLLS   100000u
#define ERASE_POLLS     20000000u
#define ERASE_SLEEPS    1000u

static XQspiPs qspi;
static bool ready;
static uint32_t sector_size = 0x10000;
static uint32_t jedec_id;
static bool (*wait_hook)(void);

/* Transfer buffers: static to keep stack use small (the FSBL and the lwIP
 * tcpip thread have small stacks) */
static u8 tx[OVERHEAD + READ_CHUNK];
static u8 rx[OVERHEAD + READ_CHUNK];

/* A command that returns data (RDID, RDSR, READ). The driver sends the real
 * tx bytes only for the first word after the command when a receive buffer is
 * given, and dummy bytes after that, so commands that send data must use
 * xfer_tx(). */
static bool xfer(u32 len)
{
    return XQspiPs_PolledTransfer(&qspi, tx, rx, len) == XST_SUCCESS;
}

/* A command that only sends (WREN, SE, PP), like AMD's
 * xqspips_flash_polled_example.c: no receive buffer */
static bool xfer_tx(u32 len)
{
    return XQspiPs_PolledTransfer(&qspi, tx, NULL, len) == XST_SUCCESS;
}

static bool write_enable(void)
{
    tx[0] = CMD_WREN;
    return xfer_tx(1);
}

static void set_addr(u8 cmd, uint32_t offset)
{
    tx[0] = cmd;
    tx[1] = (u8) (offset >> 16);
    tx[2] = (u8) (offset >> 8);
    tx[3] = (u8) offset;
}

static bool wait_ready(uint32_t max_polls, uint32_t max_sleeps, bool use_hook)
{
    uint32_t polls = 0, sleeps = 0;

    while (polls < max_polls && sleeps < max_sleeps) {
        tx[0] = CMD_RDSR;
        tx[1] = 0;
        if (!xfer(2)) {
            return false;
        }
        if ((rx[1] & SR_WIP) == 0) {
            return true;
        }
        if (use_hook && wait_hook && wait_hook()) {
            sleeps++;
        } else {
            polls++;
        }
    }
    return false;
}

bool qspi_flash_init(void)
{
    XQspiPs_Config *cfg;

#ifdef SDT
    cfg = XQspiPs_LookupConfig(XPAR_XQSPIPS_0_BASEADDR);
#else
    cfg = XQspiPs_LookupConfig(XPAR_XQSPIPS_0_DEVICE_ID);
#endif
    if (cfg == NULL || XQspiPs_CfgInitialize(&qspi, cfg, cfg->BaseAddress) != XST_SUCCESS) {
        return false;
    }
    /* Leaves linear (memory-mapped) mode, which the FSBL used for loading */
    if (XQspiPs_SetOptions(&qspi, XQSPIPS_FORCE_SSELECT_OPTION | XQSPIPS_MANUAL_START_OPTION
                | XQSPIPS_HOLD_B_DRIVE_OPTION) != XST_SUCCESS
            || XQspiPs_SetClkPrescaler(&qspi, XQSPIPS_CLK_PRESCALE_8) != XST_SUCCESS
            || XQspiPs_SetSlaveSelect(&qspi) != XST_SUCCESS) {
        return false;
    }

    /* RDID: manufacturer, device ID (2 bytes), then on Spansion S25FL-S parts
     * the ID-CFI length and the sector architecture byte (0x00 = uniform
     * 256 KB sectors, 0x01 = 64 KB sectors with 4 KB parameter sectors) */
    memset(tx, 0, 6);
    tx[0] = CMD_RDID;
    if (!xfer(6)) {
        return false;
    }
    jedec_id = ((uint32_t) rx[1] << 16) | ((uint32_t) rx[2] << 8) | rx[3];
    if (jedec_id == 0 || jedec_id == 0xFFFFFF) {
        return false;
    }
    sector_size = (rx[1] == 0x01 && rx[5] == 0x00) ? 0x40000 : 0x10000;
    ready = true;
    return true;
}

uint32_t qspi_flash_sector_size(void)
{
    return sector_size;
}

uint32_t qspi_flash_jedec_id(void)
{
    return jedec_id;
}

void qspi_flash_set_wait_hook(bool (*hook)(void))
{
    wait_hook = hook;
}

bool qspi_flash_read(uint32_t offset, uint8_t *dst, uint32_t len)
{
    if (!ready) {
        return false;
    }
    while (len) {
        uint32_t n = len < READ_CHUNK ? len : READ_CHUNK;

        set_addr(CMD_READ, offset);
        memset(tx + OVERHEAD, 0, n);
        if (!xfer(OVERHEAD + n)) {
            return false;
        }
        memcpy(dst, rx + OVERHEAD, n);
        offset += n;
        dst += n;
        len -= n;
    }
    return true;
}

bool qspi_flash_erase_sector(uint32_t offset)
{
    if (!ready || offset % sector_size != 0 || !write_enable()) {
        return false;
    }
    set_addr(CMD_SE, offset);
    if (!xfer_tx(OVERHEAD)) {
        return false;
    }
    return wait_ready(ERASE_POLLS, ERASE_SLEEPS, true);
}

bool qspi_flash_program_verify(uint32_t offset, const uint8_t *src, uint32_t len)
{
    uint32_t start = offset, total = len;
    const uint8_t *p = src;

    if (!ready) {
        return false;
    }
    while (len) {
        /* A page program must not cross a 256-byte page boundary */
        uint32_t n = PAGE_SIZE - (offset % PAGE_SIZE);

        if (n > len) {
            n = len;
        }
        if (!write_enable()) {
            return false;
        }
        set_addr(CMD_PP, offset);
        memcpy(tx + OVERHEAD, p, n);
        if (!xfer_tx(OVERHEAD + n) || !wait_ready(PROGRAM_POLLS, 1, false)) {
            return false;
        }
        offset += n;
        p += n;
        len -= n;
    }

    /* Read back */
    offset = start;
    p = src;
    len = total;
    while (len) {
        uint32_t n = len < READ_CHUNK ? len : READ_CHUNK;

        set_addr(CMD_READ, offset);
        memset(tx + OVERHEAD, 0, n);
        if (!xfer(OVERHEAD + n) || memcmp(rx + OVERHEAD, p, n) != 0) {
            return false;
        }
        offset += n;
        p += n;
        len -= n;
    }
    return true;
}
