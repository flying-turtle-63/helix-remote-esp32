# helix-remote

Télécommande sans fil pour un **Helix V EIGHT DSP MK2** (et, en théorie, les amplificateurs DSP de la plateforme Audiotec Fischer ACO : Helix, Match, Brax) : un **M5Stack AtomS3 Lite** (ESP32-S3) branché en USB sur l'amplificateur fait le pont Bluetooth LE, et une page web s'ouvre sur l'iPhone pour régler le volume, le mute, le caisson, l'équilibre, le profil, lire la tension et la température, et écrire l'EQ de sortie. Rien à démonter dans la voiture une fois l'installation faite.

> **Projet indépendant et non officiel**, sans lien avec Audiotec Fischer. Il écrit directement dans la mémoire du DSP : une mauvaise valeur peut endommager des haut-parleurs. Utilisation à vos risques. Voir « Sécurité » plus bas.

## Pourquoi
Le DSP PC-Tool d'origine est un logiciel Windows (ou macOS) qui oblige à brancher un ordinateur sur l'USB. Le Wi-Fi Commander existe, mais pas de commande simple de volume, de profil et d'EQ en Bluetooth depuis un iPhone. Ici l'Atom s'alimente et dialogue avec le V8 en USB (le V8 est la partie « hôte » pour lui), et l'iPhone parle à l'Atom en BLE.

## Matériel et logiciel testés
| Élément | Version testée |
|---|---|
| Amplificateur | Helix V EIGHT DSP MK2, firmware `2026.11.09-15:50` |
| Pont | M5Stack AtomS3 Lite (ESP32-S3), USB en mode hôte (CDC-ACM), firmware ESP-IDF 5.5.4 + NimBLE |
| Téléphone | iPhone 17, application **Bluefy** (Safari ne gère pas Web Bluetooth), mode plein écran |
| Ordinateur de mise au point | MacBook Pro (macOS), Python 3, `bleak`, SDK `atf-dsp-sdk` |
| Mesure | micro UMIK-1, streamer WiiM Mini en Toslink vers le V8 |

Le V8 s'identifie par `08 01` : modèle `VEIGHTMK2`. D'autres modèles ACO partagent le même protocole mais **n'ont pas été testés ici** (Match, Helix DSP Ultra, etc.).

## Ce qui est testé (banc, un seul haut-parleur sur la sortie A)
- **Protocole** : trames, identify, lecture du setup courant (`28 40`), télémétrie (`28 50`), lecture de toutes les commandes GET du SDK (14 commandes, voir `docs`/captures dans le dépôt privé du projet).
- **Volume, mute, caisson** : écrits dans les cellules de gain de sortie (`MOD_OUTPUTMUTE_ALG0_MUTE0..7`), validés à l'oreille. Les cellules de volume « télécommande » du SDK n'ont aucun effet.
- **Routage numérique** (matrice d'entrées) : écriture et relecture OK.
- **Profils** : bascule entre deux setups stockés dans l'amplificateur, avec coupure des gains, attente du chargement, relecture des gains de base puis montée progressive du volume. Bug corrigé : le V8 ignore la re-sélection du profil déjà actif.
- **Persistance** : volume, profil et gains de base mémorisés dans la NVS de l'Atom et rétablis au démarrage du V8.
- **Mise à jour OTA signée par BLE** (HMAC-SHA256 + SHA-256, rollback automatique si le firmware ne se valide pas en 20 s), environ 4 minutes.
- **EQ de sortie** : écriture des 5 coefficients d'un biquad dans les cellules `MOD_EQUALIZER_EQ_<sortie>1_ALG0_STAGE<n>_{B0,B1,B2,A1,A2}`. Test : creux de −9 dB à 1,6 kHz sur la sortie A, mesuré au micro : le pic de +7,5 dB (relatif à 1 kHz) passe à −1,9 dB, soit environ −9,4 dB. Retour à plat vérifié.
- **Page iPhone** : thème sombre, plein écran dans Bluefy, tuiles de tension/température avec alertes, boutons de profil.

## Ce qui n'est PAS validé
- Sens de l'**équilibre** gauche/droite (hypothèse : sorties A, C, E à gauche, B, D, F à droite), niveau du **caisson** et contenu des profils 3 et 4 : un seul haut-parleur sur le banc, à vérifier à l'oreille en voiture.
- **Température** : la valeur `0x010E` est interprétée comme 27,0 °C, non recoupée avec une sonde.
- **Tension** : décalage de −0,30 V calibré sur un seul point (12,19 V au multimètre contre 12,49 V lu). À recouper vers 13,8 V.
- Reprise du volume après un redémarrage de l'Atom : implémentée, non confirmée à l'oreille.
- Fréquence d'échantillonnage interne (48 kHz supposée) : cohérente avec la mesure du creux à 1,6 kHz, pas confirmée autrement.
- Les vu-mètres lus par le port série restent figés (le PC-Tool déclenche une mise à jour que nous n'envoyons pas) et le bloc `2A 03` est de la configuration statique.

## Sécurité
- **Les écritures du firmware sont sur liste blanche** : gains de sortie plafonnés (−10 dB), matrice d'entrées plafonnée à 0 dB, sélection de profil, EQ de sortie avec bornes. Toute autre trame est refusée.
- **Ne jamais écrire un coefficient d'EQ sans couper la sortie** : un biquad s'écrit en 5 cellules, les états intermédiaires peuvent être instables. Un « poc » dans le haut-parleur a eu lieu lors d'un essai manuel. Le firmware coupe donc la sortie, écrit A2, A1, B2, B1, B0 avec relecture de chaque cellule, refuse un biquad instable et remet l'étage à plat en cas d'échec avant de rétablir le gain.
- **Ne pas utiliser les commandes `29 …`** (mode télécommande du V8) : elles coupent le son. `0E` (reset) et `07` (déverrouillage) ne sont pas exposées.
- Les écritures sont en **RAM du DSP** : elles sont perdues à la coupure du V8 et écrasées au chargement d'un setup.
- Une seule connexion BLE à la fois : fermer la page avant d'utiliser un client Python.

## Contenu du dépôt
- `index.html` : la page (Web Bluetooth). Hébergée par GitHub Pages ; ouvrir l'adresse du site dans Bluefy.
- `firmware/` : firmware de l'AtomS3 Lite (ESP-IDF 5.5, NimBLE, USB hôte). Build : `bash firmware/build.sh` (adapter les chemins ESP-IDF). Copier `main/secret.h.example` en `main/secret.h` avec une clé HMAC aléatoire de 32 octets : elle signe les mises à jour OTA et ne doit jamais être publiée. Premier flash par câble, Atom en mode téléchargement (bouton enfoncé au branchement), puis `esptool … write_flash "@flash_args"`.
- `tools/ble_v8.py` : client Python (bleak) : état, volume, profils, `eqdip <sortie> <Hz> <dB> <Q>`, `eqflat <sortie>`. `tools/ble_ota.py` : mise à jour OTA signée.

LED de l'Atom : orange = attente du V8, vert = V8 ouvert, rouge = erreur, violet = OTA en cours, bleu bref = client BLE connecté.

## Protocole
Trame de commande `42 LEN ~LEN 01 payload SUM` (LEN = payload + 1, SUM = somme du payload modulo 256), réponse `43 LEN ~LEN 01 payload SUM`. Lecture de cellule `02 00 hi lo 00 00 00 00`, écriture `03 00 00 hi lo d0 d1 d2 d3` (virgule fixe 8.24 : `0x01000000` = 0 dB), choix de setup `1F 00 00 09 00 idx 00 00`. Adresses des cellules : fichier de paramètres du modèle du SDK.

## Remerciements et inspiration
Ce projet repose sur le travail de rétro-ingénierie du protocole publié par **Christian Probst** : [sqdk/atf-dsp-sdk](https://github.com/sqdk/atf-dsp-sdk) (SDK Python, licence MIT). Sans ses trames, ses tables de paramètres par modèle et sa documentation de l'encodage, ce pont n'existerait pas. Le SDK a servi à valider chaque commande sur le matériel avant de l'écrire dans le firmware de l'Atom.

## Licence
Voir `LICENSE`. Aucune garantie ; projet non affilié à Audiotec Fischer GmbH.
