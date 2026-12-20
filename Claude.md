# Projet : partage de fichiers USB entre deux PC via deux M5StickS3 en MTP

## Objectif
Créer un firmware qui permet d'échanger de petits fichiers entre deux PC
Windows. Chaque PC a un M5StickS3 branché en USB, vu dans l'Explorateur comme
un appareil portable MTP (sans pilote à installer). Un fichier déposé sur le
Stick d'un PC apparaît automatiquement sur le Stick de l'autre PC, sans
éjection ni manipulation.

    PC A -- USB -- Stick A  ~~~ liaison radio ~~~  Stick B -- USB -- PC B

## Matériel
- 2 x M5Stack StickS3 (SiP ESP32-S3-PICO-1-N8R8, flash 8 Mo, PSRAM 8 Mo octal)
- USB-C relié au contrôleur USB-OTG Full Speed de l'ESP32-S3 (D-/D+ = GPIO19/20)
- Écran LCD 1,14" 135x240 (ST7789P3), 2 boutons, batterie 250 mAh, PMIC M5PM1
- Port Grove (G9/G10) disponible
- Vérifie le brochage exact (boutons, LCD, PMIC) dans la doc officielle
  https://docs.m5stack.com/en/core/StickS3 avant de coder, ne le suppose pas.

## Choix techniques
- Framework : ESP-IDF (version stable récente), langage C.
- USB : TinyUSB en mode device, classe MTP. Le composant esp_tinyusb
  d'Espressif n'encapsule pas MTP : vérifie d'abord si la classe MTP device
  de TinyUSB upstream est disponible et utilisable sur ESP32-S3 (version, état,
  exemples). Si elle ne l'est pas, propose une alternative (implémentation MTP
  minimale sur la classe vendor/custom) avant de te lancer.
- Windows doit reconnaître l'appareil comme MTP sans pilote : vérifie ce qui
  est requis (descripteurs d'interface, descripteurs MS OS / compatible ID
  "MTP") et implémente-le.
- Stockage : partition dédiée dans la flash interne (environ 4 Mo), avec un
  système de fichiers résistant aux coupures d'alimentation (LittleFS par
  défaut, justifie si tu choisis autre chose). C'est le firmware qui possède
  le système de fichiers, jamais le PC.
- Liaison entre les deux Sticks : Wi-Fi (un Stick en point d'accès, l'autre en
  station, échange en TCP) par défaut. Isole cette couche derrière une
  interface pour pouvoir la remplacer par ESP-NOW ou UART sur le port Grove.
- Un seul firmware pour les deux Sticks. Le rôle (A ou B) est choisi au
  premier démarrage et mémorisé en NVS.
- Logs de debug : le port USB est occupé par MTP, donc sors les logs sur un
  UART du port Grove (ou propose un composite MTP + CDC si c'est fiable).

## Synchronisation
- Réplication au niveau fichier : chaque Stick garde une copie complète.
- Quand un fichier est ajouté, modifié ou supprimé par MTP sur un Stick, le
  changement est poussé à l'autre Stick, qui met à jour son stockage puis
  envoie l'événement MTP correspondant (ObjectAdded, ObjectRemoved,
  ObjectInfoChanged) à son PC pour que l'Explorateur se rafraîchisse.
- À la reconnexion de la liaison, resynchronisation complète par comparaison
  de manifestes (chemin, taille, date, hachage), avec marqueurs de suppression.
- Conflits : le dernier écrit gagne. Garde ça simple, l'usage est alterné.
- Un transfert interrompu ne doit jamais laisser un fichier partiel visible
  (écriture dans un fichier temporaire puis renommage).

## Interface sur le Stick
- Écran : rôle (A/B), état USB, état de la liaison, nombre de fichiers, espace
  libre, activité en cours.
- Bouton 1 : forcer une resynchronisation. Bouton 2 : appui long pour
  changer de rôle ou réinitialiser l'appairage.

## Contraintes
- USB Full Speed : pas d'optimisation de débit, vise la fiabilité.
- Fichiers de petite taille (quelques ko à 1 ou 2 Mo). Refuse proprement un
  fichier plus gros que l'espace libre.
- Dossiers : un seul niveau de sous-dossiers suffit pour la première version.

## Méthode de travail
1. Commence par vérifier les points incertains (support MTP dans TinyUSB,
   exigences Windows, brochage) et écris-moi un plan avec les risques. Attends
   ma validation avant de coder.
2. Avance ensuite par étapes testables, et arrête-toi après chacune pour que
   je teste sur le matériel :
   a. Squelette ESP-IDF, table de partitions, écran, boutons, logs UART.
   b. MTP sur un seul Stick : visible dans l'Explorateur Windows, copie,
      lecture, suppression et renommage de fichiers, persistance après reboot.
   c. Liaison Wi-Fi entre les deux Sticks et synchronisation des fichiers.
   d. Événements
   
   Les 2 M5StickS3 sont connecté au PC. Utilise le PC comme tu veux des agents pour faire des tests de debit. Il faut avoir au moins 3Mo/second. J4ai jmais utiliser completement des IA avec des agents autonome alors montre moi pour ce projet comment ca fonctionne et si il faut faire des choses en plus.
   
   