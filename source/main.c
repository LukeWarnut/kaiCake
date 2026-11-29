// OunceCake NX: dumps unencrypted RomFS/ExeFS of your own Switch 2 games,
// updates and DLC to the SD card. Runs from hbmenu on kaiHEN.
#include "common.h"
#include "content.h"
#include "dump.h"
#include "game.h"
#include "services.h"

extern PadState g_pad;

#define LIST_ROWS 34

static void ascii(char* out, size_t size, const char* in) {
    size_t n = 0;
    for (; *in && n + 1 < size; in++) {
        unsigned char c = (unsigned char)*in;
        if (c < 0x80) out[n++] = (char)c;
        else if ((c & 0xc0) == 0xc0) out[n++] = '?'; // one ? per UTF-8 character
    }
    out[n] = 0;
}

static void draw_menu(const Game* games, size_t count, size_t cursor, size_t top) {
    printf("\x1b[2J\x1b[1;1H");
    printf(APP_NAME " " APP_VERSION " - dump your own Switch 2 games to the SD card\n");
    printf("Do NOT share files you dump. Your own games, your own system.\n");
    printf("--------------------------------------------------------------------------------\n");
    for (size_t i = top; i < count && i < top + LIST_ROWS; i++) {
        char name[48];
        ascii(name, sizeof(name), games[i].name[0] ? games[i].name : "Unknown title");
        char where[32] = "";
        for (u32 s = 0; s < games[i].storage_count; s++) {
            if (s) strcat(where, ", ");
            strcat(where, storage_name(games[i].storages[s]));
        }
        printf("%s %-46s %016lX (%s)\n", i == cursor ? ">" : " ", name, games[i].title, where);
    }
    printf("\x1b[%d;1H", LIST_ROWS + 5);
    printf("--------------------------------------------------------------------------------\n");
    printf("A: dump to sdmc:" DUMP_ROOT "/<title id>   X: refresh   +: exit\n");
    printf("For NSO titles, open the title once before dumping it.\n");
    consoleUpdate(NULL);
}

static void wait_for_button(u64 mask) {
    while (appletMainLoop()) {
        padUpdate(&g_pad);
        if (padGetButtonsDown(&g_pad) & mask) return;
        consoleUpdate(NULL);
    }
}

int main(int argc, char* argv[]) {
    (void)argc;
    (void)argv;
    consoleInit(NULL);
    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    padInitializeDefault(&g_pad);
    log_init();
    oc_log(APP_NAME " " APP_VERSION);

    Result rc = services_init();
    if (R_FAILED(rc)) {
        log_rc("Start-up", rc);
        oc_log("OunceCake NX needs kaiHEN and must be started from hbmenu. Press + to exit.");
        wait_for_button(HidNpadButton_Plus);
        services_exit();
        log_exit();
        consoleExit(NULL);
        return 0;
    }

    // Keep the console awake during long dumps.
    appletSetMediaPlaybackState(true);
    appletSetAutoSleepDisabled(true);

    Dumper dumper;
    if (R_FAILED(rc = dumper_init(&dumper))) {
        log_rc("Prepare SD card output", rc);
        wait_for_button(HidNpadButton_Plus);
        goto exit;
    }

    Game* games = NULL;
    size_t count = 0;
    bool refresh = true;
    size_t cursor = 0, top = 0;

    while (appletMainLoop()) {
        if (refresh) {
            free(games);
            games = NULL;
            count = 0;
            if (R_FAILED(rc = discover_games(&games, &count))) log_rc("Get games list", rc);
            if (!count) {
                oc_log("No games were found. Press X to try again or + to exit.");
                for (;;) {
                    if (!appletMainLoop()) goto exit_games;
                    padUpdate(&g_pad);
                    const u64 down = padGetButtonsDown(&g_pad);
                    if (down & HidNpadButton_Plus) goto exit_games;
                    if (down & HidNpadButton_X) break;
                    consoleUpdate(NULL);
                }
                continue;
            }
            refresh = false;
            cursor = top = 0;
            draw_menu(games, count, cursor, top);
        }

        padUpdate(&g_pad);
        const u64 down = padGetButtonsDown(&g_pad);
        bool redraw = false;
        if (down & HidNpadButton_Plus) break;
        if (down & HidNpadButton_AnyDown && cursor + 1 < count) cursor++, redraw = true;
        if (down & HidNpadButton_AnyUp && cursor > 0) cursor--, redraw = true;
        if (down & HidNpadButton_AnyRight) cursor = cursor + LIST_ROWS < count ? cursor + LIST_ROWS : count - 1, redraw = true;
        if (down & HidNpadButton_AnyLeft) cursor = cursor > LIST_ROWS ? cursor - LIST_ROWS : 0, redraw = true;
        if (down & HidNpadButton_X) {
            printf("\x1b[2J\x1b[1;1H");
            refresh = true;
            continue;
        }
        if (down & HidNpadButton_A) {
            printf("\x1b[2J\x1b[1;1H");
            consoleUpdate(NULL);
            ui_reset_cancel();
            oc_log("Press B to cancel.");
            rc = dump_game(&games[cursor], &dumper);
            if (R_FAILED(rc)) log_rc("Dump stopped", rc);
            oc_log("Log: " LOG_PATH ". Press A to return to the list.");
            ui_reset_cancel();
            wait_for_button(HidNpadButton_A);
            redraw = true;
        }
        if (redraw) {
            if (cursor < top) top = cursor;
            if (cursor >= top + LIST_ROWS) top = cursor - LIST_ROWS + 1;
            draw_menu(games, count, cursor, top);
        }
        consoleUpdate(NULL);
    }

exit_games:
    free(games);
    dumper_exit(&dumper);
exit:
    appletSetAutoSleepDisabled(false);
    appletSetMediaPlaybackState(false);
    services_exit();
    log_exit();
    consoleExit(NULL);
    return 0;
}
