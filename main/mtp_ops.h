// Etat des operations MTP utile au reste du firmware.
#pragma once
#include <stdbool.h>

// true pendant que le PC lit un fichier (GetObject en cours). A appeler sous
// objstore_lock() : tant que le verrou est tenu, la reponse reste vraie.
bool mtp_ops_reading(void);
