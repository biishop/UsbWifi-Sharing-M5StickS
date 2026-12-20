# MTP Sync : partage de fichiers entre deux PC avec deux M5StickS3

Deux PC Windows échangent de petits fichiers sans réseau commun ni pilote à
installer. Chaque PC a un M5StickS3 branché en USB, vu dans l'Explorateur comme
un appareil portable (MTP). Un fichier déposé sur le Stick d'un PC apparaît sur
le Stick de l'autre PC.

    PC A -- USB -- Stick A  ~~~ Wi-Fi ~~~  Stick B -- USB -- PC B

![Les deux Sticks synchronisés, rôle A en haut et rôle B en bas](git_readme1.jpg)

Les deux Sticks reçoivent le même firmware. Le rôle (A ou B) se choisit au
premier démarrage.

## État

Fonctionne sur le matériel, testé avec deux Sticks branchés sur le même PC :

- Windows reconnaît chaque Stick comme appareil MTP sans pilote ("Stick A",
  "Stick B", stockage "Partage" de 5 Mo).
- Copie, lecture, renommage, suppression, dossiers (un seul niveau).
- Synchronisation dans les deux sens, y compris après une absence d'un Stick.
- Un transfert interrompu ne laisse jamais de fichier partiel.

Limite principale : l'Explorateur de Windows ne rafraîchit pas tout seul la
fenêtre d'un appareil MTP. Le fichier est bien arrivé, mais il faut appuyer
sur F5 pour le voir, ou lancer le script d'aide décrit plus bas.

## Matériel

- 2 x M5Stack StickS3 (ESP32-S3-PICO-1-N8R8, flash 8 Mo)
- 2 câbles USB-C
- Facultatif : un adaptateur USB-UART pour lire les logs (voir "Logs")

## Utilisation

1. Brancher chaque Stick sur son PC.
2. Au premier démarrage, l'écran demande le rôle : KEY1 pour A (point d'accès),
   KEY2 pour B (station). Il faut un A et un B.
3. Le Stick B cherche le Stick A, s'y appaire et le retient. L'écran affiche
   "Lien : synchronise" quand les deux sont à jour.
4. Ouvrir le Stick dans l'Explorateur et y déposer des fichiers.

| Bouton | Action |
|---|---|
| KEY1 court | Forcer une resynchronisation complète |
| KEY2 court | Créer un fichier d'essai sur le Stick |
| KEY2 long (1,5 s) | Choisir le rôle ; valider un rôle réinitialise aussi l'appairage et redémarre |
| KEY1 + KEY2 (3 s) | Passer en mode flashage |

L'écran affiche le rôle, l'état USB, l'état de la liaison, le nombre de
fichiers, l'espace libre, la batterie et la dernière activité.

## Performances mesurées

| Mesure | Valeur |
|---|---|
| Écriture par USB | environ 275 ko/s, environ 100 ko/s si la flash n'a pas encore été pré-effacée |
| Lecture par USB | environ 640 ko/s |
| Petit fichier visible sur l'autre Stick | 0,1 s après la fin de la copie |
| Fichier de 1 Mo visible sur l'autre Stick | environ 4 s |
| Fichier de 2 Mo visible sur l'autre Stick | environ 8 s |
| Rattrapage après le retour d'un Stick absent | environ 7 s |

Le débit est limité par l'USB Full Speed et surtout par l'effacement de la
flash interne. L'objectif de départ de 3 Mo/s n'est pas atteignable avec ce
matériel.

## Fonctionnement

**USB.** TinyUSB est utilisé directement (classe MTP device), sans
`esp_tinyusb`. Windows charge son pilote MTP intégré grâce à la classe
d'interface 6/1/1 ; un descripteur MS OS "MTP" est fourni en complément. Le
firmware possède le système de fichiers, jamais le PC.

**Stockage.** Partition LittleFS de 5 Mo, résistante aux coupures. Une tâche de
fond efface à l'avance les blocs libres pour accélérer les écritures.

**Liaison.** Le Stick A ouvre un point d'accès Wi-Fi `MTPSync-xxxxxx`, le
Stick B s'y connecte en TCP. Cette couche est isolée derrière `main/link.h`
pour pouvoir être remplacée par ESP-NOW ou un UART.

**Synchronisation.** Chaque Stick garde une copie complète et une petite base
(`.syncdb`, cachée) : chemin, taille, date, CRC32 et numéro de version.

- Chaque modification reçoit un numéro de version supérieur à tous ceux déjà
  vus sur les deux Sticks. La version la plus haute gagne ("le dernier écrit
  gagne"), sans dépendre d'une horloge.
- Les suppressions sont conservées comme marqueurs, pour ne pas ressusciter un
  fichier supprimé pendant l'absence de l'autre Stick.
- À chaque connexion, les deux Sticks s'annoncent toutes leurs entrées et ne
  transfèrent que ce qui diffère.
- Un fichier reçu est écrit dans un temporaire, vérifié (taille et CRC), puis
  renommé.
- Après chaque changement reçu, le Stick envoie l'événement MTP correspondant
  à son PC (ObjectAdded, ObjectRemoved, ObjectInfoChanged).

## Limites connues

- **Rafraîchissement de l'Explorateur.** Windows reçoit les événements MTP et
  interroge le Stick, mais ne redessine pas la fenêtre. Aucun événement MTP
  essayé n'y change rien (StoreRemoved/StoreAdded, DeviceInfoChanged,
  DeviceReset). Solutions : F5, ou `tools\explorer_autorefresh.ps1`.
- **Clé Wi-Fi commune.** La clé WPA2 est une constante du firmware
  (`main/link_wifi.c`), identique pour tous les Sticks. Elle évite les
  connexions accidentelles, elle ne protège pas contre quelqu'un qui a lu ce
  dépôt. À changer avant un usage réel.
- Fichiers de quelques ko à 2 Mo, un seul niveau de sous-dossiers, 256 objets
  au maximum.
- Les deux Sticks doivent être à portée Wi-Fi l'un de l'autre.
- Non testés : modification du même fichier des deux côtés en même temps,
  refus quand le stockage du Stick récepteur est plein, coupure du Stick
  émetteur pendant un envoi.

## Compilation et flashage

Prérequis : ESP-IDF v5.5. Les scripts de `tools\` supposent ESP-IDF dans
`J:\esp\esp-idf` et ses outils dans `J:\Espressif` ; adapter ces chemins dans
`tools\idf.ps1` et `tools\flash.ps1` si besoin.

    .\tools\idf.ps1 build

Une fois le firmware MTP lancé, le port série USB du Stick disparaît. Pour
reflasher, mettre le Stick en mode flashage (écran noir) par l'un de ces
moyens :

- maintenir KEY1 + KEY2 pendant 3 s ;
- créer un dossier nommé `_FLASH_` à la racine du Stick depuis l'Explorateur ;
- envoyer `D` sur l'UART de logs.

Puis :

    .\tools\flash.ps1 COM12

Le script flashe puis relance le Stick par un reset watchdog, seul moyen de
faire sortir l'ESP32-S3 du mode flashage.

## Logs

Le port USB est occupé par MTP. Les logs sortent sur l'UART0 du connecteur
Hat2-Bus (16 broches), à 921600 bauds :

| Broche Hat2-Bus | Signal | Adaptateur USB-UART |
|---|---|---|
| 1 | GND | GND |
| 10 | GPIO43, logs du Stick | RX |
| 12 | GPIO44, commandes vers le Stick | TX (facultatif) |

    python tools\read_log.py COM9 30
    python tools\uart_cmd.py COM9 D

Commandes acceptées : `D` mode flashage, `R` redémarrage, `T` fichier d'essai,
`S` resynchronisation.

## Outils de test

Les scripts PowerShell pilotent les Sticks par l'Explorateur, comme le ferait
un utilisateur. Les deux Sticks sont branchés sur le même PC.

| Script | Rôle |
|---|---|
| `tools\test_mtp.ps1 -Stick 'Stick B'` | MTP sur un Stick : copies aller-retour vérifiées, dossier, renommage, suppression, débits |
| `tools\test_sync.ps1` | Synchronisation : chaque action faite sur un Stick est vérifiée sur l'autre |
| `tools\test_sync_coupure.ps1` | Stick B absent pendant des modifications, puis redémarré en pleine réception (demande l'UART) |
| `tools\explorer_autorefresh.ps1` | Aide facultative : rafraîchit les fenêtres de l'Explorateur ouvertes sur un Stick |
| `tools\explorer_view.ps1` | Lit ce qu'une fenêtre de l'Explorateur affiche réellement |

## Organisation du code

| Fichier | Contenu |
|---|---|
| `main/main.c` | Démarrage, écran, boutons, choix du rôle |
| `main/usb_dev.c`, `main/usb_descriptors.c` | Pile USB, descripteurs, événements MTP |
| `main/mtp_ops.c` | Opérations MTP sur LittleFS |
| `main/objstore.c` | Table des objets MTP (handles et fichiers) |
| `main/storage.c`, `main/fs_preerase.c` | Montage LittleFS, pré-effacement des blocs libres |
| `main/link.h`, `main/link_wifi.c` | Liaison entre les Sticks (interface et version Wi-Fi) |
| `main/syncdb.c` | Base des versions et marqueurs de suppression |
| `main/sync.c` | Protocole de synchronisation |
| `main/pmic.c`, `main/lcd.c`, `main/buttons.c` | Alimentation M5PM1, écran ST7789, boutons |
| `Claude.md` | Cahier des charges d'origine du projet |
