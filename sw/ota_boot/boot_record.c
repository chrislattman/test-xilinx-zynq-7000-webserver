/*
 * A/B boot record. See boot_record.h.
 */
#include <string.h>

#include "boot_record.h"
#include "qspi_flash.h"

uint32_t ota_slot_offset(int slot)
{
    return slot == OTA_SLOT_B ? OTA_SLOT_B_OFFSET : OTA_SLOT_A_OFFSET;
}

const char *ota_slot_name(int slot)
{
    return slot == OTA_SLOT_A ? "A" : slot == OTA_SLOT_B ? "B" : "none";
}

int ota_slot_from_multiboot(uint32_t multiboot)
{
    uint32_t offset = multiboot * OTA_MULTIBOOT_STEP;

    if (offset == OTA_SLOT_A_OFFSET) {
        return OTA_SLOT_A;
    }
    if (offset == OTA_SLOT_B_OFFSET) {
        return OTA_SLOT_B;
    }
    return OTA_SLOT_NONE;
}

bool boot_record_bootable(const boot_record_t *r, int slot)
{
    return (slot == OTA_SLOT_B ? r->b_bootable : r->a_bootable) != 0;
}

void boot_record_set_bootable(boot_record_t *r, int slot, bool bootable)
{
    if (slot == OTA_SLOT_B) {
        r->b_bootable = bootable;
    } else {
        r->a_bootable = bootable;
    }
}

static uint32_t checksum(const boot_record_t *r)
{
    uint32_t words[sizeof(*r) / 4], sum = 0;

    memcpy(words, r, sizeof(words));
    for (unsigned i = 0; i < sizeof(words) / 4; i++) {
        if (i != 3) {       /* the checksum word itself */
            sum += words[i];
        }
    }
    return ~sum;
}

static bool valid(const boot_record_t *r)
{
    return r->id == BOOT_RECORD_ID && r->version == BOOT_RECORD_VERSION
            && r->length == sizeof(*r) && r->checksum == checksum(r)
            && r->last_booted <= OTA_SLOT_B && r->requested <= OTA_SLOT_B;
}

void boot_record_default(boot_record_t *r)
{
    memset(r, 0, sizeof(*r));
    r->id = BOOT_RECORD_ID;
    r->version = BOOT_RECORD_VERSION;
    r->length = sizeof(*r);
    r->last_booted = OTA_SLOT_A;
    r->requested = OTA_SLOT_A;
    r->a_bootable = 1;
    r->b_bootable = 0;
    r->a_offset = OTA_SLOT_A_OFFSET;
    r->b_offset = OTA_SLOT_B_OFFSET;
}

bool boot_record_read(boot_record_t *r)
{
    if (qspi_flash_read(OTA_RECORD_OFFSET, (uint8_t *) r, sizeof(*r)) && valid(r)) {
        return true;
    }
    return qspi_flash_read(OTA_RECORD_BACKUP, (uint8_t *) r, sizeof(*r)) && valid(r);
}

/* A power cut while writing the primary leaves it invalid, and the backup
 * (the old state) is used. A cut while writing the backup leaves the primary
 * (the new state) valid. */
bool boot_record_write(boot_record_t *r)
{
    static const uint32_t copies[] = { OTA_RECORD_OFFSET, OTA_RECORD_BACKUP };

    r->id = BOOT_RECORD_ID;
    r->version = BOOT_RECORD_VERSION;
    r->length = sizeof(*r);
    r->checksum = checksum(r);
    for (unsigned i = 0; i < 2; i++) {
        if (!qspi_flash_erase_sector(copies[i])
                || !qspi_flash_program_verify(copies[i], (const uint8_t *) r, sizeof(*r))) {
            return false;
        }
    }
    return true;
}

int boot_record_select(const boot_record_t *r)
{
    int last = r->last_booted, other = last == OTA_SLOT_A ? OTA_SLOT_B : OTA_SLOT_A;

    if (!boot_record_bootable(r, last) && boot_record_bootable(r, other)) {
        return other;
    }
    return r->requested;
}
