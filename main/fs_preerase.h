// Pre-effacement en tache de fond des blocs libres de LittleFS (voir fs_preerase.c).
#pragma once
#include <stdbool.h>

// A appeler une fois le systeme de fichiers monte.
void fs_preerase_start(void);

// true quand tous les blocs libres sont vierges (plus rien a preparer).
bool fs_preerase_idle(void);
