#include "common.h"
#include <sys/stat.h>

static FILE* g_log;
static bool g_status_shown;
static bool g_cancel;
PadState g_pad;

static const struct { u32 code; const char* name; } g_names[] = {
    { 0x000e05, "ContentMetaNotFound" },
    { 0x01e005, "InvalidContentMetaKey" },
    { 0x339a02, "ProgramInfoNotFound" },
    { 0x07d202, "PartitionNotFound" },
    { 0x07d802, "NcaExternalKeyNotFound" },
    { 0x1fb402, "RomNcaHeaderSignature1VerificationFailed" },
    { 0x235e02, "InvalidNcaId" },
    { 0x244802, "PartitionSignatureVerificationFailed" },
    { 0x320002, "PermissionDenied" },
    { 0x021005, "SdCardContentMetaDatabaseNotActive" },
    { 0x020a05, "GameCardContentMetaDatabaseNotActive" },
    { 0x000202, "PathNotFound" },
    { 0x000402, "PathAlreadyExists" },
    { 0x000c02, "UsableSpaceNotEnough" },
    { 0x000408, "ProgramNotFound (lr)" },
    { 0x000c08, "HtmlDocumentNotFound (lr)" },
    { 0x000e08, "AddOnContentNotFound (lr)" },
    { 0x000615, "ServiceNotRegistered (sm)" },
    { 0x000415, "NotAllowed (sm)" },
};

const char* rc_name(Result rc) {
    if (R_MODULE(rc) == OC_MODULE) {
        switch (R_DESCRIPTION(rc)) {
            case OcErr_Cancelled: return "Cancelled";
            case OcErr_Invalid: return "InvalidData";
            case OcErr_NoMemory: return "OutOfMemory";
            case OcErr_NotFound: return "NotFound";
            case OcErr_Mismatch: return "Mismatch";
            case OcErr_OriginalRequired: return "OriginalContentRequired";
            case OcErr_PathTooLong: return "PathTooLong";
            case OcErr_NoHen: return "kaiHEN unavailable";
        }
    }
    u32 c = rc_canonical(rc);
    for (size_t i = 0; i < sizeof(g_names) / sizeof(g_names[0]); i++)
        if (g_names[i].code == c) return g_names[i].name;
    return "Unknown";
}

void log_init(void) {
    mkdir("sdmc:" DUMP_ROOT, 0777);
    g_log = fopen(LOG_PATH, "a");
    if (g_log) {
        fprintf(g_log, "\n==== " APP_NAME " " APP_VERSION " ====\n");
        fflush(g_log);
    }
}

void log_exit(void) {
    if (g_log) fclose(g_log);
    g_log = NULL;
}

static void clear_status(void) {
    if (g_status_shown) {
        printf("\r\x1b[2K");
        g_status_shown = false;
    }
}

void oc_log(const char* fmt, ...) {
    char line[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);

    clear_status();
    // The console font has ASCII only.
    char shown[1024];
    size_t n = 0;
    for (const char* p = line; *p && n + 1 < sizeof(shown); p++)
        shown[n++] = ((unsigned char)*p < 0x80) ? *p : '?';
    shown[n] = 0;
    printf("%s\n", shown);
    consoleUpdate(NULL);

    if (g_log) {
        fprintf(g_log, "%s\n", line);
        fflush(g_log);
    }
}

void log_rc(const char* what, Result rc) {
    oc_log("%s: result 0x%x (%s, canonical 0x%x)", what, rc, rc_name(rc), rc_canonical(rc));
}

void ascii_text(char* out, size_t size, const char* in) {
    size_t n = 0;
    for (; *in && n + 1 < size; in++) {
        unsigned char c = (unsigned char)*in;
        if (c < 0x80) out[n++] = (char)c;
        else if ((c & 0xc0) == 0xc0) out[n++] = '?'; // one ? per UTF-8 character
    }
    out[n] = 0;
}

void status_line(const char* fmt, ...) {
    char line[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    for (char* p = line; *p; p++)
        if ((unsigned char)*p >= 0x80) *p = '?';
    line[79] = 0; // one console row
    printf("\r\x1b[2K%s", line);
    g_status_shown = true;
    consoleUpdate(NULL);
}

bool ui_poll_cancel(void) {
    if (!appletMainLoop()) g_cancel = true;
    padUpdate(&g_pad);
    if (padGetButtonsDown(&g_pad) & HidNpadButton_B) {
        if (!g_cancel) oc_log("Cancelling after the current step...");
        g_cancel = true;
    }
    return g_cancel;
}

bool ui_cancelled(void) { return g_cancel; }
void ui_reset_cancel(void) { g_cancel = false; }
