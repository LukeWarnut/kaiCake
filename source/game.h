#pragma once
#include "content.h"
#include "dump.h"
#include "mounts.h"

// Dumps every installed part of a game (base, updates, DLC, DLC updates) to
// sdmc:/kaicake/<title id>/, in the same layout that the PC version
// served over FTP.
Result dump_game(const Game* game, Dumper* d);

// The installed packages of a game.
typedef struct {
    Records bases, updates, dlc, patches;
} GameParts;

// One section that can be opened, at its place in the dump layout
// ("/base/program/0/romfs"). Candidates are tried in order.
typedef struct {
    char path[256];
    Section section;
    bool allow_absent;
    Candidate* cands;
    size_t ncands;
} GameView;

// Every section of a game, for browsing. Keep it at the address
// game_tree_open returns: the context points into it.
typedef struct {
    u64 title;
    char root[64]; // DUMP_ROOT "/<title id>"
    GameParts p;
    GameCtx g;
    bool ctx_ready;
    GameView* views;
    size_t nviews, cap;
} GameTree;

Result game_tree_open(const Game* game, GameTree** out);
void game_tree_close(GameTree* t);

// Opens a view from the first candidate that works. With allow_absent, a
// missing partition returns RC_PARTITION_NOT_FOUND straight away.
Result game_view_open(GameTree* t, const GameView* v, Mounted* m, Source* src);
