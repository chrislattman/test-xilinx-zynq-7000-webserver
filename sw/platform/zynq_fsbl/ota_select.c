/*
 * A/B slot selection in the FSBL. See ota_select.h.
 */
#include "xil_io.h"
#include "xil_printf.h"
#include "xdevcfg_hw.h"
#include "bspconfig.h"
#include "xparameters.h"
#ifdef XPAR_XUARTPS_0_BASEADDR
#include "xuartps_hw.h"
#endif

#include "fsbl.h"
#include "pcap.h"

#include "boot_record.h"
#include "ota_select.h"
#include "qspi_flash.h"

#define MULTIBOOT_REG   (XPS_DEV_CFG_APB_BASEADDR + XDCFG_MULTIBOOT_ADDR_OFFSET)

static u32 multiboot(void)
{
    return Xil_In32(MULTIBOOT_REG) & PCAP_MBOOT_REG_REBOOT_OFFSET_MASK;
}

/* Reboots so the BootROM starts the image at the given flash offset. The SLCR
 * is already unlocked (main() does that first). */
static void reset_to(u32 offset)
{
#if defined(STDOUT_BASEADDRESS) && defined(XPAR_XUARTPS_0_BASEADDR)
    /* Let the UART finish sending, or the last message is cut off by the
     * reset (same as OutputStatus() in main.c) */
    while ((Xil_In32(STDOUT_BASEADDRESS + XUARTPS_SR_OFFSET) & XUARTPS_SR_TXEMPTY) == 0) {
    }
#endif
    Xil_Out32(MULTIBOOT_REG, offset / OTA_MULTIBOOT_STEP);
    /* Not a fallback: clear our marks so the BootROM boots normally */
    ClearFSBLIn();
    Xil_Out32(REBOOT_STATUS_REG, Xil_In32(REBOOT_STATUS_REG) & ~FSBL_FAIL_MASK);
    __asm__ volatile("dsb\n\tisb");
    Xil_Out32(PS_RST_CTRL_REG, PS_RST_MASK);
    while (1) {
    }
}

void OtaSelectorRun(void)
{
    boot_record_t r;
    int slot = OTA_SLOT_A;

    if (multiboot() != 0) {
        return;     /* running from a slot: carry on as the normal FSBL */
    }

    if (!qspi_flash_init()) {
        xil_printf("A/B selector: QSPI flash init failed\r\n");
    } else {
        if (!boot_record_read(&r)) {
            xil_printf("A/B selector: no valid boot record, creating one (slot A)\r\n");
            boot_record_default(&r);
            if (!boot_record_write(&r)) {
                xil_printf("A/B selector: writing the boot record failed\r\n");
            }
        }
        slot = boot_record_select(&r);
        if (r.last_booted != slot) {
            /* Recorded before the slot runs, so a trial image that never
             * confirms itself is not booted again on the next reset */
            r.last_booted = (uint8_t) slot;
            if (!boot_record_write(&r)) {
                xil_printf("A/B selector: writing the boot record failed\r\n");
            }
        }
    }
    xil_printf("A/B selector: booting slot %s\r\n", ota_slot_name(slot));
    reset_to(ota_slot_offset(slot));
}

void OtaSlotFailed(void)
{
    boot_record_t r;
    int slot;

    if ((Xil_In32(BOOT_MODE_REG) & BOOT_MODES_MASK) != QSPI_MODE
            || (slot = ota_slot_from_multiboot(multiboot())) == OTA_SLOT_NONE) {
        return;     /* not booted through the selector: stock fallback */
    }
    xil_printf("FSBL: loading slot %s failed, marking it not bootable\r\n", ota_slot_name(slot));
    if (qspi_flash_init() && boot_record_read(&r) && boot_record_bootable(&r, slot)) {
        boot_record_set_bootable(&r, slot, false);
        if (!boot_record_write(&r)) {
            xil_printf("FSBL: writing the boot record failed\r\n");
        }
    }
    reset_to(OTA_SELECTOR_OFFSET);
}
