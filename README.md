# helix-remote
Télécommande Web Bluetooth du Helix V8 (via l'Atom « Helix-remote »). Page statique `index.html`, à ouvrir dans Bluefy sur iPhone.

## Contenu
- `index.html` : la page (Web Bluetooth).
- `firmware/` : firmware de l'AtomS3 Lite (ESP-IDF 5.5, NimBLE, USB hôte vers le V8). Build : `bash firmware/build.sh` (adapter les chemins ESP-IDF). Copier `main/secret.h.example` en `main/secret.h` avec une clé HMAC aléatoire de 32 octets : elle signe les mises à jour OTA et ne doit jamais être publiée.
- `tools/` : clients Python (bleak) : `ble_v8.py` (état, volume, profils, EQ de sortie `eqdip` / `eqflat`) et `ble_ota.py` (mise à jour OTA signée par BLE).

Le firmware n'accepte que des écritures sur liste blanche (gains de sortie plafonnés, matrice d'entrées, choix du profil, EQ de sortie avec coupure de la sortie pendant l'écriture). Protocole du V8 : SDK public `atf-dsp-sdk` (MIT).
