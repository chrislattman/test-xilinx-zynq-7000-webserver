#ifndef OTA_H
#define OTA_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * Over-the-air firmware update with A/B slots and automatic rollback.
 *
 * The flash holds two slots, A and B. The running image is in one of them and
 * an upload goes into the other. After the upload the board reboots into the
 * new image, which runs on trial: it must call ota_confirm() once it is
 * healthy. If it never gets there (crash, hang, no network), a watchdog resets
 * the board and the previous image boots again (rollback).
 *
 * The board-specific parts (QSPI slots, boot record, SWDT, BOOT.BIN checks) are
 * in ota.c; the slot selection at boot is in the FSBL (ota_select.c).
 */

/** Call once from main(), before vTaskStartScheduler(). */
void ota_boot_init(void);

/**
 * Call once the firmware is known to be working (network up, server running).
 * On a trial boot this makes the image permanent and stops the rollback
 * watchdog.
 */
void ota_confirm(void);

/* Status, for the web UI */
const char *ota_running_slot_name(void);        /* "A", "B" or "none" */
const char *ota_target_slot_name(void);         /* "A", "B" or "none" */
const char *ota_state(void);                    /* "trial" or "confirmed" */
const char *ota_last_update(void);              /* "none", "applied" or "rolled back" */
/** NULL when uploads are possible, otherwise the reason they aren't. */
const char *ota_update_unavailable_reason(void);

/*
 * Upload API. Only one upload can be active at a time. All of these are called
 * from the lwIP tcpip thread (httpd callbacks). Each returns false and sets
 * *err to a human-readable message on failure.
 */
/** max_len bounds the image size; the caller checks that the whole file arrived. */
bool ota_upload_begin(uint32_t max_len, const char **err);
bool ota_upload_write(const uint8_t *data, size_t len, const char **err);
/** Validates the image, finishes writing it and marks it to be tried next boot. */
bool ota_upload_finish(const char **err);
/** Abandons the active upload; the target slot is left unbootable. */
void ota_upload_abort(void);
bool ota_upload_active(void);

/** Reboots into the freshly written slot after delay_ms. */
void ota_reboot_into_update(uint32_t delay_ms);

#endif
