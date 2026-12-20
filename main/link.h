// Liaison entre les deux Sticks, vue comme un flux d'octets fiable et ordonne.
//
// Cette interface est la seule chose que la synchronisation connait du
// transport. L'implementation actuelle est link_wifi.c (Stick A en point
// d'acces, Stick B en station, TCP). La remplacer par ESP-NOW ou par un UART
// sur le port Grove revient a reecrire ces fonctions.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#define LINK_READABLE 1
#define LINK_WRITABLE 2

// Demarre la liaison pour le role 'A' ou 'B'. L'etablissement et les
// reconnexions sont geres en tache de fond.
esp_err_t link_start(char role);

// true si une connexion est etablie. *session change a chaque nouvelle
// connexion : l'appelant sait ainsi qu'il doit repartir de zero.
bool link_connected(uint32_t *session);

// Attend des donnees a lire (et de la place pour ecrire si want_write).
// Renvoie une combinaison de LINK_READABLE / LINK_WRITABLE, 0 si le delai expire,
// -1 si la liaison est perdue.
int link_poll(bool want_write, int timeout_ms);

// Lecture / ecriture non bloquantes : nombre d'octets traites (0 = rien pour
// l'instant), -1 si la liaison est perdue.
int link_read(void *buf, size_t max);
int link_write(const void *buf, size_t len);

// Ferme la connexion courante (erreur de protocole, silence du pair...).
void link_drop(void);

// Texte court pour l'ecran ("AP MTPSync-xxxxxx", "recherche", "connecte"...).
void link_status(char *buf, size_t len);

// Oublie le pair memorise (reinitialisation de l'appairage).
void link_forget_peer(void);
