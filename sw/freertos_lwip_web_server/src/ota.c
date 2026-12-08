/*
 * Over-the-air firmware update for the Arty Z7-20 (Zynq-7000). See ota.h.
 *
 * - Slots are fixed regions of QSPI flash, each holding a full BOOT.BIN
 *   (FSBL, bitstream, this app). The FSBL at offset 0 picks the slot from the
 *   boot record (see ../../ota_boot/boot_record.h and the FSBL's
 *   ota_select.c), sets the BootROM's multiboot register to it and resets.
 * - An uploaded BOOT.BIN is held in DDR until the whole file has arrived. It
 *   is then checked (boot header and partition headers), written to the other
 *   slot (first sector last), and the boot record is updated so the selector
 *   boots it next, on trial.
 * - A trial image is one whose slot is not marked bootable. ota_confirm()
 *   marks it bootable. If the system watchdog (SWDT) resets the board first,
 *   the selector sees that the slot it booted last is not bootable and boots
 *   the other one instead.
 *
 * The board_* functions are the Zynq-specific part; the update flow that uses
 * them is at the end of the file.
 */
#include <string.h>

#include "xil_io.h"
#include "xil_printf.h"
#include "xparameters.h"
#include "xparameters_ps.h"
#include "xdevcfg_hw.h"
#include "xwdtps_hw.h"
#include "FreeRTOS.h"
#include "task.h"

#include "boot_record.h"
#include "ota.h"
#include "qspi_flash.h"

#define OTA_LOG(...) do { xil_printf(__VA_ARGS__); xil_printf("\r\n"); } while (0)

/* How long a trial boot gets to call ota_confirm() before it is rolled back.
 * Must be longer than server.c's DHCP timeout (120 s): the static fallback
 * address counts as a working network. */
#define OTA_TRIAL_DEADLINE_MS   180000

/* Watchdog period while on trial; the guard task feeds it every second until
 * the deadline */
#define OTA_WATCHDOG_MS         8000

/* State of this boot, filled in by board_boot_init() */
typedef struct {
    const char *running;        /* slot this image runs from: "A", "B" or "none" */
    const char *target;         /* slot an upload goes to: "A", "B" or "none" */
    bool        trial;          /* this image hasn't been confirmed yet */
    const char *last_update;    /* "none", "applied" or "rolled back" */
    const char *setup_error;    /* why uploads can't work on this boot, or NULL */
} boot_state_t;

static void board_wdt_feed(void);

/* ---- Zynq-7000 registers (UG585) ---- */

#define SLCR_UNLOCK_REG         (XPS_SYS_CTRL_BASEADDR + 0x008)
#define SLCR_UNLOCK_KEY         0xDF0Du
#define PSS_RST_CTRL_REG        (XPS_SYS_CTRL_BASEADDR + 0x200)
#define BOOT_MODE_REG           (XPS_SYS_CTRL_BASEADDR + 0x25C)
#define BOOT_MODE_MASK          0x7u
#define BOOT_MODE_QSPI          0x1u
#define MULTIBOOT_REG           (XPS_DEV_CFG_APB_BASEADDR + XDCFG_MULTIBOOT_ADDR_OFFSET)
#define MULTIBOOT_MASK          0x1FFFu

/* System watchdog. Its clock is CPU_1x; 108.333 MHz in this design
 * (xlnx,wdt-clk-freq-hz in sw/platform/hw/sdt/pcw.dtsi). The BSP has the
 * register definitions but no XPAR_XWDTPS_0 entry, so it is driven directly. */
#define SWDT_BASE               XPS_WDT_BASEADDR
#define SWDT_CLK_HZ             108333336u
#define SWDT_PRESCALE           4096u   /* XWDTPS_CCR_PSCALE_4096 */

/* ---- BOOT.BIN format (UG585 "Boot Header", UG821 partition headers) ---- */

#define BH_WIDTH_DETECT         0x020   /* 0xAA995566 */
#define BH_IMAGE_ID             0x024   /* "XNLX" */
#define BH_FSBL_OFFSET          0x030
#define BH_FSBL_LENGTH          0x034
#define BH_CHECKSUM             0x048   /* ~sum of the words at 0x020-0x044 */
#define BH_PART_HDR_TABLE       0x09C   /* byte offset of the partition headers */
#define BH_SIZE                 0x8C0   /* boot header + register init table */
#define PH_WORDS                16      /* one partition header */
#define PH_MAX                  32

/* ---- State ---- */

static int running_slot = OTA_SLOT_NONE;
static int target_slot = OTA_SLOT_NONE;
static bool was_trial;
static boot_record_t record;    /* as last read or written */

/* The whole upload, until it is checked and written. In DDR (.bss). */
static uint8_t image[OTA_SLOT_SIZE] __attribute__((aligned(32)));
static uint32_t image_len, image_max;

static uint32_t rd32(const uint8_t *p, uint32_t off)
{
    uint32_t v;

    memcpy(&v, p + off, sizeof(v));
    return v;
}

/* Lets other FreeRTOS tasks run while an erase is in progress */
static bool flash_wait_hook(void)
{
    if (xTaskGetSchedulerState() != taskSCHEDULER_RUNNING) {
        return false;
    }
    vTaskDelay(1);
    return true;
}

/* ---- Boot / rollback ---- */

static void board_boot_init(boot_state_t *boot)
{
    uint32_t multiboot = Xil_In32(MULTIBOOT_REG) & MULTIBOOT_MASK;

    /* From now on any reset (watchdog, soft reset, FSBL fallback) goes back
     * through the selector at offset 0. Otherwise a watchdog reset during a
     * trial would make the BootROM boot the trial slot again directly. */
    Xil_Out32(MULTIBOOT_REG, 0);

    if ((Xil_In32(BOOT_MODE_REG) & BOOT_MODE_MASK) != BOOT_MODE_QSPI) {
        boot->setup_error = "not booted from QSPI flash (JTAG or SD boot)";
        return;
    }
    running_slot = ota_slot_from_multiboot(multiboot);
    if (running_slot == OTA_SLOT_NONE) {
        boot->setup_error = "not booted through the A/B selector (see README)";
        return;
    }
    boot->running = ota_slot_name(running_slot);

    if (!qspi_flash_init()) {
        boot->setup_error = "QSPI flash init failed";
        return;
    }
    qspi_flash_set_wait_hook(flash_wait_hook);
    if (!boot_record_read(&record)) {
        boot->setup_error = "no valid boot record in flash";
        return;
    }

    was_trial = !boot_record_bootable(&record, running_slot);
    boot->trial = was_trial;

    /* The selector only boots a slot other than the requested one when the
     * requested one was on trial and never confirmed: a rollback */
    if (record.requested != running_slot) {
        OTA_LOG("OTA: slot %s was not confirmed; rolled back to slot %s",
                ota_slot_name(record.requested), boot->running);
        boot->last_update = "rolled back";
        record.requested = (uint8_t) running_slot;
        if (!boot_record_write(&record)) {
            boot->setup_error = "writing the boot record failed";
            return;
        }
    }

    target_slot = running_slot == OTA_SLOT_A ? OTA_SLOT_B : OTA_SLOT_A;
    boot->target = ota_slot_name(target_slot);
    boot->setup_error = NULL;
}

static void board_wdt_start(uint32_t timeout_ms)
{
    /* The counter restarts from (CRV << 12) | 0xFFF and counts down at
     * SWDT_CLK_HZ / SWDT_PRESCALE */
    uint64_t ticks = (uint64_t) timeout_ms * (SWDT_CLK_HZ / 1000u) / SWDT_PRESCALE;
    uint32_t crv = (uint32_t) ((ticks + 0xFFFu) >> 12);

    if (crv == 0) {
        crv = 1;
    } else if (crv > (XWDTPS_CCR_CRV_MASK >> XWDTPS_CCR_CRV_SHIFT)) {
        crv = XWDTPS_CCR_CRV_MASK >> XWDTPS_CCR_CRV_SHIFT;
    }
    Xil_Out32(SWDT_BASE + XWDTPS_ZMR_OFFSET, XWDTPS_ZMR_ZKEY_VAL);     /* disabled */
    Xil_Out32(SWDT_BASE + XWDTPS_CCR_OFFSET, XWDTPS_CCR_CKEY_VAL
            | ((crv << XWDTPS_CCR_CRV_SHIFT) & XWDTPS_CCR_CRV_MASK) | XWDTPS_CCR_PSCALE_4096);
    /* Enabled, with the system reset output on */
    Xil_Out32(SWDT_BASE + XWDTPS_ZMR_OFFSET, XWDTPS_ZMR_ZKEY_VAL | XWDTPS_ZMR_RSTEN_MASK
            | XWDTPS_ZMR_WDEN_MASK);
    board_wdt_feed();
}

static void board_wdt_feed(void)
{
    Xil_Out32(SWDT_BASE + XWDTPS_RESTART_OFFSET, XWDTPS_RESTART_KEY_VAL);
}

static void board_wdt_stop(void)
{
    Xil_Out32(SWDT_BASE + XWDTPS_ZMR_OFFSET, XWDTPS_ZMR_ZKEY_VAL);
}

static bool board_buy(const char **err)
{
    boot_record_set_bootable(&record, running_slot, true);
    record.requested = (uint8_t) running_slot;
    if (!boot_record_write(&record)) {
        *err = "writing the boot record failed";
        return false;
    }
    return true;
}

static const char *board_confirmed(void)
{
    /* A trial boot only happens after an update */
    return was_trial ? "applied" : NULL;
}

/* ---- Upload ---- */

static bool board_upload_begin(uint32_t max_len, const char **err)
{
    if (max_len < BH_SIZE) {
        *err = "the file is too small to be a BOOT.BIN";
        return false;
    }
    image_len = 0;
    image_max = max_len;
    return true;
}

static bool board_upload_write(const uint8_t *data, size_t len, const char **err)
{
    if (len > image_max - image_len) {
        *err = "more data than Content-Length";
        return false;
    }
    if (len > sizeof(image) - image_len) {
        *err = "the image is larger than a slot (6.5 MB)";
        return false;
    }
    memcpy(image + image_len, data, len);
    image_len += (uint32_t) len;
    return true;
}

static void board_upload_abort(void)
{
    /* Nothing was written to flash yet */
    image_len = 0;
}

/* Checks what the BootROM and FSBL will check before using the image */
static bool check_boot_bin(const char **err)
{
    uint32_t sum = 0, off, fsbl_off, fsbl_len, pht;
    int n;

    if (image_len < BH_SIZE) {
        *err = "the file is too small to be a BOOT.BIN";
        return false;
    }
    if (rd32(image, BH_WIDTH_DETECT) != 0xAA995566u || rd32(image, BH_IMAGE_ID) != 0x584C4E58u) {
        *err = "not a Zynq-7000 boot image (BOOT.BIN)";
        return false;
    }
    for (off = BH_WIDTH_DETECT; off < BH_CHECKSUM; off += 4) {
        sum += rd32(image, off);
    }
    if (rd32(image, BH_CHECKSUM) != ~sum) {
        *err = "the boot header checksum is wrong";
        return false;
    }
    fsbl_off = rd32(image, BH_FSBL_OFFSET);
    fsbl_len = rd32(image, BH_FSBL_LENGTH);
    if (fsbl_len == 0 || fsbl_off < BH_SIZE || fsbl_off > image_len || fsbl_len > image_len - fsbl_off) {
        *err = "the boot image's FSBL is missing or truncated";
        return false;
    }

    /* Partition headers, up to the all-zero terminator */
    pht = rd32(image, BH_PART_HDR_TABLE);
    for (n = 0; ; n++) {
        uint32_t h[PH_WORDS], hsum = 0;
        bool empty = true;

        if (n == PH_MAX || pht < BH_SIZE || pht > image_len
                || (uint32_t) (n + 1) * sizeof(h) > image_len - pht) {
            *err = "the boot image's partition table is malformed or truncated";
            return false;
        }
        memcpy(h, image + pht + (uint32_t) n * sizeof(h), sizeof(h));
        for (int i = 0; i < PH_WORDS - 1; i++) {
            hsum += h[i];
            empty = empty && h[i] == 0;
        }
        if (h[PH_WORDS - 1] != ~hsum) {
            *err = "a partition header checksum is wrong";
            return false;
        }
        if (empty) {
            break;
        }
        /* h[2]: total partition length, h[5]: data offset, both in words */
        if ((uint64_t) h[5] * 4 + (uint64_t) h[2] * 4 > image_len) {
            *err = "the boot image is truncated";
            return false;
        }
    }
    if (n < 2) {
        *err = "the boot image has no application (only an FSBL)";
        return false;
    }
    return true;
}

static bool board_upload_finish(const char **err)
{
    uint32_t base = ota_slot_offset(target_slot), sector = qspi_flash_sector_size();
    uint32_t end = (image_len + sector - 1) / sector * sector;

    if (!check_boot_bin(err)) {
        return false;
    }

    /* Mark the target not bootable before touching it, in case it holds an
     * older confirmed image and power is lost halfway */
    if (boot_record_bootable(&record, target_slot)) {
        boot_record_set_bootable(&record, target_slot, false);
        if (!boot_record_write(&record)) {
            *err = "writing the boot record failed";
            return false;
        }
    }

    OTA_LOG("OTA: writing %lu bytes to slot %s at 0x%lx (this takes a while)",
            (unsigned long) image_len, ota_slot_name(target_slot), (unsigned long) base);
    /* The first sector (boot header) goes last, so a half-written slot never
     * looks like a boot image to the BootROM */
    for (uint32_t off = 0; off < end; off += sector) {
        if (!qspi_flash_erase_sector(base + off)) {
            *err = "flash erase failed";
            return false;
        }
    }
    for (uint32_t off = sector; off < image_len; off += sector) {
        uint32_t n = image_len - off < sector ? image_len - off : sector;

        if (!qspi_flash_program_verify(base + off, image + off, n)) {
            *err = "flash write or verify failed";
            return false;
        }
    }
    if (!qspi_flash_program_verify(base, image, image_len < sector ? image_len : sector)) {
        *err = "flash write or verify failed";
        return false;
    }

    /* Boot it next, on trial (still not bootable) */
    record.requested = (uint8_t) target_slot;
    if (!boot_record_write(&record)) {
        *err = "writing the boot record failed";
        return false;
    }
    return true;
}

static void reboot_task(void *params)
{
    vTaskDelay(pdMS_TO_TICKS((uint32_t) (uintptr_t) params));
    /* Back through the selector, which now picks the new slot */
    Xil_Out32(MULTIBOOT_REG, 0);
    Xil_Out32(SLCR_UNLOCK_REG, SLCR_UNLOCK_KEY);
    Xil_Out32(PSS_RST_CTRL_REG, 1);
    while (1) {
    }
}

static void board_reboot_into_update(uint32_t delay_ms)
{
    if (xTaskCreate(reboot_task, "Reboot", 256, (void *) (uintptr_t) delay_ms,
            configMAX_PRIORITIES - 1, NULL) != pdPASS) {
        reboot_task((void *) 0);
    }
}

/* ---- Update flow (trial, confirm, rollback guard, uploads) ---- */

/* Written by ota_boot_init() before the scheduler starts */
static boot_state_t boot = {
    .running = "none",
    .target = "none",
    .last_update = "none",
    .setup_error = "not initialised",
};
static volatile bool confirmed;
static bool buy_failed;

/* tcpip thread only */
static bool upload_active;

/*
 * Feeds the watchdog until the image is confirmed or the trial deadline
 * passes. After the deadline the watchdog resets the board, and the previous
 * image boots again.
 */
static void boot_guard_task(void *params)
{
    TickType_t start = xTaskGetTickCount();
    bool announced = false;

    (void) params;
    while (!confirmed) {
        if (xTaskGetTickCount() - start < pdMS_TO_TICKS(OTA_TRIAL_DEADLINE_MS)) {
            board_wdt_feed();
        } else if (!announced) {
            OTA_LOG("OTA: image not confirmed within %d ms, letting the watchdog roll it back",
                    (int) OTA_TRIAL_DEADLINE_MS);
            announced = true;
        }
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
    vTaskDelete(NULL);
}

void ota_boot_init(void)
{
    board_boot_init(&boot);

    if (boot.trial) {
        /* Arm the watchdog before anything else can hang. The guard task
         * keeps it fed only until the trial deadline. */
        board_wdt_start(OTA_WATCHDOG_MS);
        if (xTaskCreate(boot_guard_task, "BootGuard", 512, NULL, tskIDLE_PRIORITY + 1, NULL) != pdPASS) {
            OTA_LOG("OTA: could not start the boot guard; the watchdog will roll back");
        }
    }
    OTA_LOG("OTA: running from slot %s (%s)%s%s", boot.running, boot.trial ? "trial" : "confirmed",
            boot.setup_error ? ", updates unavailable: " : "", boot.setup_error ? boot.setup_error : "");
}

void ota_confirm(void)
{
    const char *err, *result;

    if (confirmed) {
        return;
    }
    if (boot.trial) {
        if (!board_buy(&err)) {
            /* Not confirmed: leave the guard running so the watchdog rolls back */
            OTA_LOG("OTA: confirming the image failed: %s", err);
            buy_failed = true;
            return;
        }
        board_wdt_stop();
        OTA_LOG("OTA: image in slot %s confirmed", boot.running);
    }
    if ((result = board_confirmed()) != NULL) {
        boot.last_update = result;
    }
    confirmed = true;
}

const char *ota_running_slot_name(void) { return boot.running; }
const char *ota_target_slot_name(void)  { return boot.target; }
const char *ota_state(void)             { return confirmed ? "confirmed" : "trial"; }
const char *ota_last_update(void)       { return boot.last_update; }

const char *ota_update_unavailable_reason(void)
{
    if (boot.setup_error) {
        return boot.setup_error;
    }
    if (buy_failed) {
        return "confirming this image failed; it will be rolled back";
    }
    if (!confirmed) {
        return "waiting for this image to be confirmed";
    }
    return NULL;
}

bool ota_upload_active(void)
{
    return upload_active;
}

bool ota_upload_begin(uint32_t max_len, const char **err)
{
    const char *reason = ota_update_unavailable_reason();

    if (upload_active) {
        *err = "another upload is in progress";
        return false;
    }
    if (reason) {
        *err = reason;
        return false;
    }
    if (!board_upload_begin(max_len, err)) {
        return false;
    }
    upload_active = true;
    OTA_LOG("OTA: receiving up to %lu bytes for slot %s", (unsigned long) max_len, boot.target);
    return true;
}

bool ota_upload_write(const uint8_t *data, size_t len, const char **err)
{
    if (!upload_active) {
        *err = "no upload in progress";
        return false;
    }
    return board_upload_write(data, len, err);
}

bool ota_upload_finish(const char **err)
{
    if (!upload_active) {
        *err = "no upload in progress";
        return false;
    }
    upload_active = false;
    if (!board_upload_finish(err)) {
        return false;
    }
    OTA_LOG("OTA: slot %s written and checked; it boots on trial next", boot.target);
    return true;
}

void ota_upload_abort(void)
{
    if (upload_active) {
        upload_active = false;
        board_upload_abort();
    }
}

void ota_reboot_into_update(uint32_t delay_ms)
{
    board_reboot_into_update(delay_ms);
}
