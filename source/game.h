#pragma once
#include "content.h"
#include "dump.h"

// Dumps every installed part of a game (base, updates, DLC, DLC updates) to
// sdmc:/ouncecake/<title id>/, in the same layout that the PC version
// served over FTP.
Result dump_game(const Game* game, Dumper* d);
