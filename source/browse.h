#pragma once
#include "content.h"
#include "dump.h"

// Lets the user walk a game's sections and files in the dump layout and
// dump single files with A. Returns true when the user asked to exit the app.
bool browse_game(const Game* game, Dumper* d);
