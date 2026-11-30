// kaiCake: OunceCake for Switch 2 homebrew (hbmenu + libounce + kaiHEN).
// Port of https://github.com/misshexa66/OunceCake. GPLv2, see LICENSE.
#pragma once

#include <switch.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define APP_NAME "kaiCake"
#define APP_VERSION "1.0.0"

// Where dumps and the log go on the SD card.
#define DUMP_ROOT "/kaicake"
#define LOG_PATH "sdmc:/kaicake/kaicake.log"

// Our own result module, for errors that are not from a system service.
#define OC_MODULE 499
#define OC_ERR(n) MAKERESULT(OC_MODULE, (n))
enum {
    OcErr_Cancelled = 1,
    OcErr_Invalid = 2,
    OcErr_NoMemory = 3,
    OcErr_NotFound = 4,
    OcErr_Mismatch = 5,
    OcErr_OriginalRequired = 6,
    OcErr_PathTooLong = 7,
    OcErr_NoHen = 8,
};

// Canonical result codes that OunceCake reacts to (module | description << 9).
#define RC_CONTENT_META_NOT_FOUND 0x000e05
#define RC_SD_DB_NOT_ACTIVE 0x021005
#define RC_GC_DB_NOT_ACTIVE 0x020a05
#define RC_PARTITION_NOT_FOUND 0x07d202
#define RC_NCA_EXTERNAL_KEY_NOT_FOUND 0x07d802
#define RC_PARTITION_SIGNATURE_FAILED 0x244802

static inline u32 rc_canonical(Result rc) { return rc & 0x3fffff; }
static inline bool rc_is(Result rc, u32 canonical) { return R_FAILED(rc) && rc_canonical(rc) == canonical; }

const char* rc_name(Result rc);

// Logging: to the console and to LOG_PATH.
void log_init(void);
void log_exit(void);
void oc_log(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
void log_rc(const char* what, Result rc);
// Copies UTF-8 text for the console font, which has ASCII only: one ? per
// other character.
void ascii_text(char* out, size_t size, const char* in);
// Single status line that log lines overwrite.
void status_line(const char* fmt, ...) __attribute__((format(printf, 1, 2)));

// Input and cancellation. ui_poll_cancel() reads the pad; B or a request to
// exit from the system sets the cancel flag.
bool ui_poll_cancel(void);
bool ui_cancelled(void);
void ui_reset_cancel(void);

static inline u64 rd64(const void* p) { u64 v; memcpy(&v, p, 8); return v; }
static inline u32 rd32(const void* p) { u32 v; memcpy(&v, p, 4); return v; }
static inline u16 rd16(const void* p) { u16 v; memcpy(&v, p, 2); return v; }

// A content path as returned by ncm/lr, NUL-terminated.
#define CONTENT_PATH_BYTES 0x301
