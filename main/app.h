// Etat partage de l'application, utilise par les couches USB / MTP.
#pragma once

// 'A' ou 'B'.
char app_role(void);

// Numero de serie (adresse MAC en hexadecimal, 12 caracteres).
const char *app_serial(void);

// Texte court affiche sur la ligne "Act." de l'ecran.
void app_set_activity(const char *text);

// Demande le passage en mode flashage (traite par la tache principale).
void app_request_download(void);
