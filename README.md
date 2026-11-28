# Smart Greenhouse – Digital Twin (Cloud-Version)

Gruppenprojekt im Modul *Technologies and Trends in Digitalization and Connectivity*.

| Teil | Dienst | Datei |
|---|---|---|
| Dashboard | GitHub Pages | `index.html` |
| Broker | EMQX Serverless (MQTT über TLS, 8883 / WSS 8084) | – |
| Datenbank | Supabase (Postgres) | `supabase/01_tabellen.sql`, `supabase/02_funktionen.sql` |
| ESP32 | Arduino | `firmware/greenhouse_esp32_cloud/` |

## Einrichtung
1. **Supabase:** `supabase/01_tabellen.sql`, danach `supabase/02_funktionen.sql` im SQL Editor ausführen.
2. **EMQX:** unter Access Control → Authentication die Benutzer `esp32` und `dashboard` anlegen.
3. **Firmware:** Bibliothek *WiFiManager* (tzapu) installieren, in der `.ino` bei `MQTT_PASS` das Passwort von `esp32` eintragen (nicht committen!), hochladen.
   Kennt der ESP32 kein WLAN, öffnet er das WLAN **Greenhouse-Setup** zur Einrichtung per Handy.
4. **Dashboard:** Settings → Pages → Branch `main`, Ordner `/ (root)`. Beim ersten Öffnen unter „Verbindung“ das Passwort von `dashboard` eintragen (bleibt nur im Browser gespeichert).

Passwörter gehören nicht ins Repository. Supabase-URL und *publishable key* dürfen öffentlich sein; was damit erlaubt ist, regeln die Policies (lesen + hinzufügen).
