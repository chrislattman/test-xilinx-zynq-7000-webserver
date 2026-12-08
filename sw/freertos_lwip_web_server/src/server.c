#include <stdio.h>
#include <string.h>

#include "lwip/apps/httpd.h"
#include "lwip/def.h"
#include "lwip/pbuf.h"
#include "lwip/sys.h"
#include "lwip/tcpip.h"
#include "lwipopts.h"
#include "xgpio.h"
#include "xil_printf.h"
#include "xparameters.h"
#include "xstatus.h"
#include "FreeRTOS.h"
#include "task.h"

#include "network.h"
#include "ota.h"

#define THREAD_STACKSIZE 1024 // in words, i.e. 4 KiB
// How long to wait for a DHCP lease before falling back to a static address.
// OTA_TRIAL_DEADLINE_MS in ota.c must stay longer than this.
#define DHCP_TIMEOUT_MS 120000

/*
 * This is from the AXI GPIO IP axi_gpio_0 in the block design. The first
 * channel GPIO is mapped to leds_4bits and the second channel GPIO2 is mapped
 * to rgb_led.
 */
#define LED_CHANNEL 1
#define LED0_MASK   0x1 // 0x1 is the bitmask for LED0; 0x2, 0x4, 0x8 for other LEDs

#if !LWIP_TCPIP_CORE_LOCKING
#error "LWIP_TCPIP_CORE_LOCKING must be 1 (httpd is started with the core lock held)"
#endif

static XGpio gpio_instance;

/*
 * Firmware update web page on lwIP's httpd. Pages are compiled in from html/
 * (see the build files). The .json files use SSI: httpd replaces each
 * <!--#tag--> with the text from ssi_handler().
 */

// Delay between the upload response and the reboot, so the response gets out
#define REBOOT_DELAY_MS 1500

static const char *ssi_tags[] = {
    "part",     // running slot
    "state",    // "trial" or "confirmed"
    "update",   // empty if uploads are possible, else the reason they aren't
    "last",     // result of the previous update
    "build",    // build time of the running firmware
    "target",   // slot an upload goes to
    "ok",       // result of the last upload: true/false
    "msg",      // message for the last upload
};

// Result of the most recent upload, served by /upload.json. Only touched from
// the tcpip thread (httpd callbacks and SSI), so no locking is needed.
static bool upload_ok;
static const char *upload_msg = "";
static void *upload_conn;

// Copies a string into a fixed-size buffer, always terminated. Returns the
// length copied. (Used instead of snprintf to keep the tcpip thread's stack
// use small.)
static size_t copy_str(char *dst, size_t size, const char *src)
{
    size_t n = 0;

    if (size == 0) {
        return 0;
    }
    while (src[n] != '\0' && n + 1 < size) {
        dst[n] = src[n];
        n++;
    }
    dst[n] = '\0';
    return n;
}

static u16_t ssi_handler(int index, char *insert, int insert_len)
{
    const char *value;

    switch (index) {
    case 0: value = ota_running_slot_name(); break;
    case 1: value = ota_state(); break;
    case 2: value = ota_update_unavailable_reason(); break;
    case 3: value = ota_last_update(); break;
    case 4: value = __DATE__ " " __TIME__; break;
    case 5: value = ota_target_slot_name(); break;
    case 6: value = upload_ok ? "true" : "false"; break;
    case 7: value = upload_msg; break;
    default: return 0;
    }
    // All values are fixed strings without quotes or backslashes, so they can
    // be placed in JSON strings as they are
    return (u16_t) copy_str(insert, (size_t) insert_len, value ? value : "");
}

/*
 * multipart/form-data parsing for the upload form in html/index.html. The body
 * looks like this, and only the file bytes are passed on to ota.h:
 *
 *   --<boundary>\r\n
 *   Content-Disposition: form-data; name="file"; filename="..."\r\n
 *   Content-Type: application/octet-stream\r\n
 *   \r\n
 *   <file bytes>\r\n
 *   --<boundary>--\r\n
 *
 * The form has a single field, so the first part is the file. The file ends
 * at the first "\r\n--<boundary>", which is found while streaming.
 */
#define MP_BOUNDARY_MAX 70      // RFC 2046 limit

static struct {
    char   delim[4 + MP_BOUNDARY_MAX];  // "\r\n--" + boundary
    size_t dlen;
    size_t match;       // bytes of delim matched so far (held back from ota.h)
    bool   in_data;     // past the part headers
    bool   done;        // end of the file seen
    char   hdr[512];    // "\r\n" + the opening delimiter and part headers
    size_t hdr_len;
} mp;

// Takes the boundary from the request's Content-Type header
static bool mp_init(const char *headers, u16_t len)
{
    const char *b = lwip_strnistr(headers, "boundary=", len);
    size_t avail, blen = 0;
    bool quoted;

    if (b == NULL) {
        return false;
    }
    b += strlen("boundary=");
    avail = len - (size_t) (b - headers);
    quoted = avail > 0 && *b == '"';
    if (quoted) {
        b++;
        avail--;
    }
    while (blen < avail && b[blen] != '\0' && b[blen] != '\r' && b[blen] != ';'
            && b[blen] != '"' && (quoted || b[blen] != ' ')) {
        blen++;
    }
    if (blen == 0 || blen > MP_BOUNDARY_MAX) {
        return false;
    }
    memset(&mp, 0, sizeof(mp));
    memcpy(mp.delim, "\r\n--", 4);
    memcpy(mp.delim + 4, b, blen);
    mp.dlen = 4 + blen;
    // The body starts with "--<boundary>"; a leading CRLF lets the same
    // delimiter match it
    memcpy(mp.hdr, "\r\n", 2);
    mp.hdr_len = 2;
    return true;
}

static bool mp_write(const uint8_t *data, size_t len, const char **err)
{
    return len == 0 || ota_upload_write(data, len, err);
}

// File bytes, up to the closing delimiter. A partial match at the end of one
// pbuf is held back in mp.match until the next pbuf decides it.
static bool mp_data(const uint8_t *p, size_t n, const char **err)
{
    size_t run = 0;     // start of the pending run of file bytes in p

    for (size_t i = 0; i < n && !mp.done; i++) {
        if (p[i] == (uint8_t) mp.delim[mp.match]) {
            if (mp.match == 0 && !mp_write(p + run, i - run, err)) {
                return false;
            }
            if (++mp.match == mp.dlen) {
                mp.done = true;     // the rest is the epilogue ("--\r\n")
            }
            run = i + 1;
        } else if (mp.match > 0) {
            // Not the delimiter after all: the held-back bytes were file data.
            // '\r' only occurs at the start of the delimiter (boundaries
            // can't contain it), so only this byte can start a new match.
            if (!mp_write((const uint8_t *) mp.delim, mp.match, err)) {
                return false;
            }
            mp.match = p[i] == '\r' ? 1 : 0;
            run = mp.match ? i + 1 : i;
        }
    }
    if (!mp.done && mp.match == 0) {
        return mp_write(p + run, n - run, err);
    }
    return true;
}

static bool mp_feed(const uint8_t *p, size_t n, const char **err)
{
    if (!mp.in_data && n > 0) {
        size_t old = mp.hdr_len, take = LWIP_MIN(n, sizeof(mp.hdr) - mp.hdr_len), end;

        memcpy(mp.hdr + mp.hdr_len, p, take);
        mp.hdr_len += take;
        if (memcmp(mp.hdr, mp.delim, LWIP_MIN(mp.hdr_len, mp.dlen)) != 0) {
            *err = "malformed multipart/form-data body";
            return false;
        }
        // Find the blank line ending the part headers
        for (end = mp.dlen; end + 4 <= mp.hdr_len; end++) {
            if (memcmp(mp.hdr + end, "\r\n\r\n", 4) == 0) {
                break;
            }
        }
        if (end + 4 > mp.hdr_len) {
            if (mp.hdr_len == sizeof(mp.hdr)) {
                *err = "multipart part headers too long";
                return false;
            }
            return true;    // all of p was taken; wait for more
        }
        mp.in_data = true;
        p += end + 4 - old;
        n -= end + 4 - old;
    }
    return mp.in_data ? mp_data(p, n, err) : true;
}

/*
 * lwIP httpd POST callbacks (LWIP_HTTPD_SUPPORT_POST) for the form's
 * POST /upload. The browser shows /upload.json as the result.
 */
err_t httpd_post_begin(void *connection, const char *uri,
        const char *http_request, u16_t http_request_len,
        int content_len, char *response_uri, u16_t response_uri_len,
        u8_t *post_auto_wnd)
{
    const char *err;

    (void) post_auto_wnd;
    if (strcmp(uri, "/upload") != 0) {
        copy_str(response_uri, response_uri_len, "/404.html");
        return ERR_VAL;
    }
    // Checked before touching upload_msg or mp, which belong to the active upload
    if (ota_upload_active()) {
        copy_str(response_uri, response_uri_len, "/busy.json");
        return ERR_INPROGRESS;
    }
    upload_ok = false;
    copy_str(response_uri, response_uri_len, "/upload.json");
    if (content_len <= 0) {
        upload_msg = "the request has no Content-Length";
        return ERR_VAL;
    }
    if (!mp_init(http_request, http_request_len)) {
        upload_msg = "expected a multipart/form-data upload";
        return ERR_VAL;
    }
    // The file is smaller than the body, so Content-Length bounds its size
    if (!ota_upload_begin((uint32_t) content_len, &err)) {
        upload_msg = err;
        return ERR_VAL;
    }
    response_uri[0] = '\0';
    upload_conn = connection;
    upload_msg = "the upload was incomplete";
    return ERR_OK;
}

err_t httpd_post_receive_data(void *connection, struct pbuf *p)
{
    const char *err;
    err_t ret = ERR_OK;

    if (connection == upload_conn && ota_upload_active()) {
        for (struct pbuf *q = p; q != NULL; q = q->next) {
            if (!mp_feed(q->payload, q->len, &err)) {
                upload_msg = err;
                ota_upload_abort();
                ret = ERR_VAL;
                break;
            }
        }
    } else {
        ret = ERR_VAL;
    }
    // The application owns the pbuf
    pbuf_free(p);
    return ret;
}

// Called when the body is complete, after an error, or when the client
// disconnects mid-upload
void httpd_post_finished(void *connection, char *response_uri, u16_t response_uri_len)
{
    const char *err;

    if (connection != upload_conn) {
        copy_str(response_uri, response_uri_len, "/404.html");
        return;
    }
    upload_conn = NULL;
    if (ota_upload_active()) {
        if (!mp.done) {
            ota_upload_abort();     // upload_msg already says it was incomplete
        } else if (ota_upload_finish(&err)) {
            upload_ok = true;
            upload_msg = "image accepted, rebooting into it";
            ota_reboot_into_update(REBOOT_DELAY_MS);
        } else {
            upload_msg = err;
        }
    }
    xil_printf("Upload %s: %s\r\n", upload_ok ? "succeeded" : "failed", upload_msg);
    copy_str(response_uri, response_uri_len, "/upload.json");
}

// httpd uses lwIP's raw API: call with the lwIP core lock held
static void web_server_start(void)
{
    http_set_ssi_handler(ssi_handler, ssi_tags, LWIP_ARRAYSIZE(ssi_tags));
    httpd_init();
}

static void blink(int times, int ms)
{
    for (int i = 0; i < times; i++) {
        XGpio_DiscreteWrite(&gpio_instance, LED_CHANNEL, LED0_MASK);
        vTaskDelay(pdMS_TO_TICKS(ms));
        XGpio_DiscreteWrite(&gpio_instance, LED_CHANNEL, 0x0);
        vTaskDelay(pdMS_TO_TICKS(ms));
    }
}

/**
 * @brief Brings up Ethernet and the web server, then confirms the firmware.
 *
 * If this image was just installed by an update and anything here fails (or
 * hangs), ota_confirm() is never reached and the image is rolled back.
 *
 * @param params unused
 */
static void main_task(__attribute__((unused)) void *params)
{
    xil_printf("\r\n\r\n-----lwIP httpd firmware update server (Zynq-7000) ------\r\n");
    xil_printf("Firmware built %s %s\r\n", __DATE__, __TIME__);

    // AXI GPIO for the LEDs (like cyw43_arch_init() on the Pico, which also
    // sets up its LED). The XGpio functions assert on an uninitialized
    // instance, so stop if this fails.
    if (XGpio_Initialize(&gpio_instance, XPAR_XGPIO_0_BASEADDR) != XST_SUCCESS) {
        xil_printf("XGpio_Initialize failed\r\n");
        vTaskDelete(NULL);
    }
    XGpio_SetDataDirection(&gpio_instance, LED_CHANNEL, 0x0); // all outputs
    XGpio_DiscreteWrite(&gpio_instance, LED_CHANNEL, 0x0);    // all LEDs off

    // Bring up lwIP, the Ethernet MAC, and the PHY
    if (network_init() != 0) {
        // If the link fails, blink the LED once
        xil_printf("network_init failed\r\n");
        blink(1, 500);
        vTaskDelete(NULL);
    }

    // Get an IP address. If DHCP times out, a static fallback address is used
    // and the server still runs, but the LED blinks once to flag it.
    if (network_connect_timeout_ms(DHCP_TIMEOUT_MS) != 0) {
        blink(1, 500);
    } else {
        // If the link succeeds, blink the LED twice and quickly
        blink(2, 250);
    }

    // httpd uses lwIP's raw API, so it must be started with the core lock held
    LOCK_TCPIP_CORE();
    web_server_start();
    UNLOCK_TCPIP_CORE();
    xil_printf("Serving on port %d\r\n", HTTPD_SERVER_PORT);

    // The network works and the server is listening: keep this firmware
    ota_confirm();

    // httpd runs in lwIP's tcpip thread; nothing more to do here
    vTaskDelete(NULL);
}

int main()
{
    // Before anything else, so a trial image that hangs is still rolled back
    ota_boot_init();

    // Any thread using lwIP should be created using sys_thread_new
    sys_thread_new("main_thrd", main_task, NULL, THREAD_STACKSIZE, DEFAULT_THREAD_PRIO);

    vTaskStartScheduler();

    // vTaskStartScheduler() only returns if there wasn't enough FreeRTOS heap
    // to create the idle or timer task. Returning from main() on bare metal
    // isn't meaningful, so stop here instead.
    while (1);
    return 0;
}
