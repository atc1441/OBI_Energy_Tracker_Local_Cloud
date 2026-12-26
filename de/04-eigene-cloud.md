# 04 · Eigene Cloud anbinden (🇩🇪)

Das Gateway auf **deinen** MQTTS‑Broker statt der Hersteller‑Cloud bringen — damit deine Energiedaten lokal
bleiben und dir das Gerät gehört.

> ➡️ **Kompaktes Schritt‑für‑Schritt‑Manual: [../ANLEITUNG.md](../ANLEITUNG.md)** (1‑to‑Done). Diese Seite
> ist die ausführliche Referenz.

> 🧙 **Mehr als eine Bridge?** [`tools/provision_wizard.py`](../04-connect-your-own-cloud/tools/provision_wizard.py)
> führt die folgenden Schritte interaktiv aus und fragt jeden Wert nur einmal: BLE-Name, TEA-Key, PKI,
> Broker, Provisionierung, OTA-Verlauf bis zum letzten Chunk. Er ruft dabei nur dieselben Skripte auf, fragt
> vor einem Eingriff in die Firewall und löscht nichts. Beigesteuert von @nboehlke
> ([#141](https://github.com/atc1441/OBI_Energy_Tracker_Local_Cloud/issues/141)).

## Schritt 0 — TEA‑Key des Geräts holen <a id="schritt-0--tea-key-des-geräts-holen"></a>
Alles Weitere braucht den **16‑Byte‑TEA‑Key** (verschlüsselt den BLE‑Steuerkanal; einer pro Gerät). Zwei
Wege — der Cloud‑Weg ist am einfachsten und braucht keinen Hardware‑Zugang.

### Weg 1 — aus der Cloud (am einfachsten — nur OBI‑Login + BLE‑Name nötig)
Du brauchst nur **drei Dinge**: eine OBI‑Email, das Passwort und den **BLE‑Namen** — das `OBI-XXXXXX`, das
das Gerät ausstrahlt (mit einem beliebigen BLE‑Scanner auslesen — er steht *nicht* auf dem Gerät). Dieser Name *ist* die Challenge‑ID. Das
Gerät muss **nicht** auf deinem Konto registriert sein — jedes gültige OBI‑Login funktioniert, und der
Endpunkt gibt den Key für das angefragte `OBI-XXXXXX` zurück (siehe [03-security.md](03-security.md)).

```mermaid
flowchart LR
    subgraph IN["Du gibst ein"]
      E["Email"]
      P["Passwort"]
      N["BLE-Name<br/>OBI-XXXXXX"]
    end
    E --> L["① Login<br/>www.obi.de/regi/auth/api/public/login"]
    P --> L
    L --> T["JWT-Token"]
    T --> Q["② Challenge<br/>energy-tracking-backend…/bluetooth-challenges"]
    N --> Q
    Q --> K(["🔑 16-Byte-TEA-Key"])
```

**Am einfachsten — ein Script, drei Eingaben:**
```bash
python tools/fetch_tea_key.py
#   OBI account email:            deine@mail.de
#   OBI account password:         ********
#   Device BLE name (OBI-XXXXXX): OBI-XXXXXX
#   → TEA key for OBI-XXXXXX: 00112233445566778899AABBCCDDEEFF
```

> **`SSL: CERTIFICATE_VERIFY_FAILED`?** Python traut der Zertifikatskette der Cloud nicht — typisch bei
> einem frischen python.org-Build auf macOS (dort einmal `Install Certificates.command` ausführen) oder in
> einem Firmennetz, das TLS aufbricht: dessen Root-CA liegt im Zertifikatsspeicher des Betriebssystems und
> nicht dort, wo Python sucht. Abhilfe: `pip install truststore` — das Script nutzt den Speicher des
> Betriebssystems automatisch, sobald das Paket da ist
> ([#122](https://github.com/atc1441/OBI_Energy_Tracker_Local_Cloud/issues/122)) — oder das CA-Bundle
> selbst angeben: `SSL_CERT_FILE=/pfad/zur/ca.pem`. Die Prüfung nicht abschalten: über diese Verbindung
> geht dein Account-Passwort.

**Oder per Hand (curl):**
```bash
# ① einloggen → Token
TOKEN=$(curl -s https://www.obi.de/regi/auth/api/public/login \
  -H 'content-type: application/json' -H 'x-app-type: b2c' -H 'User-Agent: heyOBI APP' \
  -d '{"email":"deine@mail.de","password":"DEIN_PASSWORT","country":"DE"}' | jq -r .token)

# ② Gerät-Key anfragen (jedes gültige Login + BLE-Name; keine Konto-Besitz-Prüfung)
curl -s https://energy-tracking-backend.prod-eks.dbs.obi.solutions/bluetooth-challenges \
  -H "authorization: Bearer $TOKEN" \
  -H 'accept: application/vnd.obi.companion.energy-tracking.bluetooth-challenge.v1+json' \
  -H 'content-type: application/json' \
  -d '{"btChallengeId":"OBI-XXXXXX"}'
# → {"key":"<32 hex = dein 16-Byte-TEA-Key>"}
```
Hinweis: der Endpunkt prüft **keinen** Geräte‑Besitz — ein gültiges Login plus der `OBI-XXXXXX`‑Name reicht,
um den Key des Geräts zu bekommen. Nutze es für dein eigenes Gerät. (Der UART‑Weg unten braucht gar keine Cloud.)

### Weg 2 — per UART (physischer Zugang zum Gateway)
Ohne Konto: `C5 5C 00 08 00 00 FE 31` (cmd 49) auf UART0 senden, oder im
[../06-tools/obi_uart_config.html](../06-tools/obi_uart_config.html) auf **„Read IDs & TEA key"** klicken.
Details: [03-uart-config.md](03-uart-config.md).

### Außerdem nötig
- Ein Rechner im selben LAN wie das Gateway (dein Broker‑Host).
- Python: `pip install cryptography bleak paho-mqtt`.

## Der Ablauf
```mermaid
flowchart TD
    K["TEA-Key holen<br/>(Cloud oder UART cmd 49)"] --> G["gen_certs.py --host LAN-IP"]
    G --> S["mqtts_server.py :8883<br/>(Fleet-Provisioning + Logging)"]
    G --> P["ble_provision.py --unbind<br/>CA + Claim-Cert + Broker-URL + WLAN pushen"]
    P --> D{Gateway verbindet neu zu DEINEM Broker}
    S --> D
    D --> T["Provision → permanentes Cert → Telemetrie/OTA über MQTTS"]
```

1. **PKI erzeugen** (CA, Server‑Cert für deine LAN‑IP, Claim‑Cert, festes „permanentes" Cert, `ble_config.json`):
   ```bash
   cd tools
   python gen_certs.py --host 192.168.1.50        # LAN-IP deines Brokers
   ```
2. **Broker starten** (TLS 8883, beantwortet `$aws/certificates/create` und `…/provision`, loggt alles):
   ```bash
   python mqtts_server.py --host 0.0.0.0 --port 8883
   ```
3. **Config per BLE pushen** — WLAN setzen, CA + Claim‑Cert + Broker‑`url` übergeben und im selben Schritt
   vom vorigen Besitzer **entbinden**:
   ```bash
   python ble_provision.py --config pki/ble_config.json --key <TEA-KEY> --unbind \
       --ssid <dein-wlan> --password <dein-wlan-pw>
   ```
   (Oder das Web‑Tool [../06-tools/obi_gateway_ble.html](../06-tools/obi_gateway_ble.html) und die
   `SetTMPCertificate`‑Felder aus `ble_config.json` einfügen.
   Hierbei ist es wichtig, die im JSON escapten Zeilenumbrüche (`\n`) durch normale Zeilenumbrüche zu 
   ersetzen bzw. zu unescapen, um die Werte verwenden zu können.
   Unter Linux steckt Web Bluetooth dort hinter einem Flag — vorher 
   `chrome://flags/#enable-experimental-web-platform-features` aktivieren und den Browser neu starten.)

   > ⚠️ **Stolperstein Stock‑Firmware 1.0.1:** Das WLAN‑Passwort wird geräteseitig nur bis **32 Byte**
   > korrekt verarbeitet — ein längeres wird stillschweigend abgeschnitten bzw. abgelehnt, und die Bridge
   > verbindet sich nicht. Auf einer Stock‑(Nicht‑Custom‑)Firmware das Passwort auf ≤32 Zeichen halten.

Danach: Gateway ins WLAN → `mqtts://<dein-host>:8883` → `CreateKeysAndCertificate` + `RegisterThing` → dein
**permanentes** Cert → Reconnect → Telemetrie. Alles im Broker‑Log sichtbar. Ab hier läuft alles über
**MQTTS gegen deinen Server**.

## Zum „consistent" (festen) Cert
`gen_certs.py` erzeugt ein **permanentes Cert, das der Broker jedes Mal zurückgibt** — das Gerät hat immer
dieselbe Identität, kein Neu‑Churn. `mqtts_server.py` antwortet auf `$aws/certificates/create` mit diesem
Cert und auf den Provisioning‑Publish mit einem `thingName`.

## Eigene Firmware flashen <a id="eigene-firmware-flashen"></a>
Der ROM‑Download‑Modus ist per eFuse gesperrt (siehe [03-firmware-layout.md](03-firmware-layout.md)), also
**kein** Reflash über UART/JTAG. Aber das MQTT‑Selbst‑Update ist **unsigniert** (nur Integritäts‑Hash) —
ein Gerät an *deiner* Cloud akzeptiert also jedes Image, das du auslieferst. `mqtts_server.py` kann eins
pushen:

```bash
# Gerät ist bereits gegen deinen Broker provisioniert (Schritte oben). Dann:
python mqtts_server.py --host 0.0.0.0 --port 8883 --ota-firmware fw.bin
```
Wenn das Gerät (neu) verbindet und subscribed, schickt der Server den 23‑Byte‑Offer, das Gerät ackt und
zieht das Image in 512‑Byte‑Chunks, und bei 100 % rebootet es in `fw.bin`. Im Log erscheinen
`-> OTA offer …`, eine Reihe `-> OTA chunk offset=…  [LAST …]`, dann verbindet das Gerät auf der neuen
Version. Das genaue Wire‑Protokoll: [03-cloud-api.md#ota](03-cloud-api.md#ota).

**An echter Hardware verifiziert:** eine Bridge wurde so `1.0.1 → 1.2.1` geflasht — sie bootete das neue
Image (`system start! soft version:1.2.1` auf UART) und meldete danach `firmware_version: "1.2.1"`.

Zwei Dinge nimmt dir das Tool ab (beide auf die harte Tour gelernt):
- **Es bietet nach 100 % nicht erneut an.** Nach dem letzten Chunk setzt es ein Done‑Flag; wenn das frisch
  geflashte Gerät rebootet und neu subscribed, bekommt es **nicht** denselben Offer nochmal — sonst gäbe es
  eine Reflash‑Schleife. Der Server kann laufen bleiben.
- **Die Bridge updatet danach evtl. den *Reader*.** Nach dem Reboot zog die 1.2.x‑Bridge ein **Reader**‑
  Image über denselben `firmware-data-request`‑Kanal (anderer `offset`‑Strom) und flashte den Reader über
  LoRa (`upgradeserver device … upgrade success`, Reader `32.0.0 → 57.0.0`). Servierst du das nicht, laufen
  die Requests einfach in einen Timeout — folgenlos. Reader‑Images serviert dieses Tool noch nicht.

**Ein Image zum Flashen bekommen:**
- **Die Firmware dieses Projekts** — `tools/Precompiled_Open_Obi_Energy_Tracker_replacement_firmware_1.0.22.bin`
  ist genau die und für die meisten das Ziel: die Bridge wird damit zu einem **vollständig lokalen** Gateway
  mit Weboberfläche und Home‑Assistant‑Anbindung
  ([`open_obi_energy_meter`](../open_obi_energy_meter/README.md)). Bewusst eine **alte Version** — sie muss nur
  einmal booten, aktualisiert wird danach über die eigene Weboberfläche (siehe unten). Den neuesten Build für
  dieses Board gibt es als `obi_gateway_c3-‹version›.bin` auf der
  [Releases‑Seite](https://github.com/atc1441/OBI_Energy_Tracker_Local_Cloud/releases).
- **Stock‑Image** (zum Wiederherstellen, Downgrade oder Studieren): vom Hersteller ziehen mit
  [`tools/obi_ota_download.py`](../04-connect-your-own-cloud/tools/obi_ota_download.py) — spielt den OTA‑Client
  des Geräts mit einem Cloud‑Cert für deine Bridge (aus `POST /device-provisionings`).
- **Vom eigenen Gerät dumpen** (kein Cert nötig, sobald die Custom‑Firmware läuft): die Web‑Debug‑Seite
  kann den ganzen SPI‑Flash lesen — beide OTA‑Slots, also bekommst du die laufende *und* die vorherige
  Firmware‑Version. Schritt für Schritt + wie man den Dump in einzelne Partitionen splittet:
  [04-flash-dumpen.md](04-flash-dumpen.md).
- **Custom‑Image**: jedes gültige ESP32‑C3‑App‑Partition‑Image (beginnt mit `0xE9`), gegen diese Hardware
  gebaut. `--ota-version` setzt nur den Versions‑String im Offer (kosmetisch).

> ⚠️ **Das flasht dein Gateway wirklich neu — der einzige destruktive Schritt hier.** Ein falsches oder
> inkompatibles Image kann das Gerät den neuen Slot nicht booten lassen. Absicherung: die Boot‑Partition
> wird erst bei 100 % umgeschaltet (vorher abbrechen ist sicher), und ESP‑IDF‑App‑Rollback kann ein Image
> zurücknehmen, das sich nicht bestätigt — aber mach das bewusst, am besten nachdem du das aktuelle
> Stock‑Image gesichert hast. Nichts hiervon zielt auf den Hersteller; eigenes Gerät, eigene Cloud.

> 💡 **Eine Bridge, die nach dem Flashen verschwindet, ist normal.** Die lokale Firmware meldet sich weder
> am Broker noch per BLE. Entweder hängt sie schon in deinem WLAN (dann IP im Router suchen, es kommt kein
> Hotspot) oder sie wartet auf ihrem eigenen WLAN `OpenOBI-XXXXXX` — siehe
> [Nach dem Boot der lokalen Firmware](#nach-dem-flashen)
> ([#139](https://github.com/atc1441/OBI_Energy_Tracker_Local_Cloud/issues/139)).

### Nach dem Boot der lokalen Firmware: sie verlässt deinen Broker — kein Defekt <a id="nach-dem-flashen"></a>
Die Ersatz‑Firmware spricht **weder** das MQTT‑ noch das BLE‑Protokoll des Herstellers. Sobald sie bootet:

- dein `mqtts_server.py`‑Log bleibt still, die Bridge verbindet sich dort nie wieder,
- `ble_scan.py` findet kein `OBI-XXXXXX`‑Gerät mehr,
- in der heyOBI‑App ist die Bridge verschwunden.

Alles drei ist so gewollt. Auf der WLAN‑Seite gibt es **zwei normale Ausgänge** — prüfe zuerst diesen hier:

- **Es hängt schon in deinem WLAN** — bei einer umgeflashten Stock‑Bridge häufig der Fall, und dann kommt
  **gar kein Hotspot**. Die Station‑Zugangsdaten liegen in der NVS‑Partition, die sich beide Firmwares
  teilen: SSID und Passwort, die der Stock‑Bridge per BLE eingerichtet wurden, stehen noch drin und die neue
  Firmware nimmt sie einfach. Die Geräte‑MAC ändert sich beim Flashen auch nicht, dein Router führt das Gerät
  also meist unter demselben Eintrag — oft auf derselben IP wie vorher. `http://‹ip›/` aufrufen, Dashboard da.
- **Sonst kommt der Setup‑Hotspot**: mit dem offenen WLAN **`OpenOBI-XXXXXX`** verbinden (Endung = letzte
  3 Bytes der Geräte‑MAC, damit weißt du auch, wonach du im Router suchst), **<http://192.168.4.1/>** öffnen,
  WLAN eintragen, speichern. Das Dashboard liegt danach unter der eigenen IP des Geräts.

Hotspot später wieder nötig: Taste am Gehäuse halten. Sobald das Dashboard erreichbar ist, direkt am Gateway
auf die aktuelle Version aktualisieren: **Einstellungen → Firmware** holt das neueste GitHub‑Release für
dieses Board selbst, oder unter **/update** eine `.bin` von Hand hochladen.

Ab hier redet das Gateway direkt mit *deinem* MQTT‑Broker bzw. Home Assistant, und die Tools in diesem
Ordner haben ihre Arbeit getan — nötig sind sie erst wieder, wenn du ein **Stock**‑Image zurückspielen willst.

## MITM‑Variante (Gerät bleibt in der App „echt")
`mitm_proxy.py` sitzt zwischen Gerät und echter Cloud: das Gerät provisioniert lokal gegen dich, während du
eine echte Cloud‑Verbindung als Thing des Geräts hältst und App‑Traffic durchreichst — so bleibt das
Gateway in der App online, während du in der Mitte alles siehst/änderst. Walkthrough:
[04-tools.md](04-tools.md).

Siehe auch: [04-eigener-ap.md](04-eigener-ap.md) für die WLAN/DNS‑Seite.
