// kaiCake: dumps unencrypted RomFS/ExeFS of your own Switch 2 games,
// updates and DLC to the SD card. Runs from hbmenu on kaiHEN.
#include "common.h"
#include "browse.h"
#include "content.h"
#include "dump.h"
#include "game.h"
#include "services.h"

extern PadState g_pad;

#define LIST_ROWS 34


static void draw_menu(const Game* games, size_t count, size_t cursor, size_t top) {
    printf("\x1b[2J\x1b[1;1H");
    printf(APP_NAME " " APP_VERSION " - dump your own Switch 2 games to the SD card\n");
    printf("Do NOT share files you dump. Your own games, your own system.\n");
    printf("--------------------------------------------------------------------------------\n");
    for (size_t i = top; i < count && i < top + LIST_ROWS; i++) {
        char name[48];
        ascii_text(name, sizeof(name), games[i].name[0] ? games[i].name : "Unknown title");
        char where[32] = "";
        for (u32 s = 0; s < games[i].storage_count; s++) {
            if (s) strcat(where, ", ");
            strcat(where, storage_name(games[i].storages[s]));
        }
        printf("%s %-46s %016lX (%s)\n", i == cursor ? ">" : " ", name, games[i].title, where);
    }
    printf("\x1b[%d;1H", LIST_ROWS + 5);
    printf("--------------------------------------------------------------------------------\n");
    printf("A: select   X: refresh   +: exit\n");
    printf("For NSO titles, open the title once before dumping it.\n");
    consoleUpdate(NULL);
}

enum { MODE_EXIT = -2, MODE_NONE = -1, MODE_DUMP_ALL, MODE_BROWSE };

static const char* const g_modes[] = {
    "Dump everything (base, updates and DLC)",
    "Browse the files and pick what to dump",
};

static void draw_modes(const Game* game, int cursor) {
    char name[64];
    ascii_text(name, sizeof(name), game->name[0] ? game->name : "Unknown title");
    printf("\x1b[2J\x1b[1;1H");
    printf(APP_NAME " " APP_VERSION " - dump your own Switch 2 games to the SD card\n");
    printf("Do NOT share files you dump. Your own games, your own system.\n");
    printf("--------------------------------------------------------------------------------\n");
    printf("%s [%016lX]\n\n", name, game->title);
    for (int i = 0; i < 2; i++) printf("%s %s\n", i == cursor ? ">" : " ", g_modes[i]);
    printf("\nFiles are saved to sdmc:" DUMP_ROOT "/%016lX/\n", game->title);
    printf("\x1b[%d;1H", LIST_ROWS + 5);
    printf("--------------------------------------------------------------------------------\n");
    printf("A: select   B: back   +: exit\n");
    printf("For NSO titles, open the title once before dumping it.\n");
    consoleUpdate(NULL);
}

// Asks what to do with a game: a mode, MODE_NONE for back or MODE_EXIT.
static int pick_mode(const Game* game) {
    int cursor = 0;
    draw_modes(game, cursor);
    while (appletMainLoop()) {
        padUpdate(&g_pad);
        const u64 down = padGetButtonsDown(&g_pad);
        if (down & HidNpadButton_Plus) return MODE_EXIT;
        if (down & HidNpadButton_B) return MODE_NONE;
        if (down & HidNpadButton_A) return cursor;
        if (down & (HidNpadButton_AnyDown | HidNpadButton_AnyUp)) {
            cursor ^= 1;
            draw_modes(game, cursor);
        }
        consoleUpdate(NULL);
    }
    return MODE_EXIT;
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
        oc_log("kaiCake needs kaiHEN and must be started from hbmenu. Press + to exit.");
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
            const int mode = pick_mode(&games[cursor]);
            if (mode == MODE_EXIT) break;
            if (mode == MODE_BROWSE && browse_game(&games[cursor], &dumper)) break;
            if (mode != MODE_DUMP_ALL) {
                draw_menu(games, count, cursor, top);
                continue;
            }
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
