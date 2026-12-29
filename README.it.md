# Firmware personalizzato per GPS208 V6

[English](README.md) · Italiano

<p align="center"><img src="docs/images/gps208.png" width="447" alt="GPS208 V6: due porte uplink e otto porte PoE"></p>

Firmware sostitutivo per il processore di gestione (WCH CH579F) dello switch PoE 8+2
porte **GPS208 V6**: pagina web locale, console seriale e adozione UniFi, senza il
cloud del produttore.

> [!WARNING]
> **Sperimentale, ma funzionante.** Provato su un GPS208 V6 vero: rete, pagina web,
> aggiornamento dal browser, PoE, funzioni di switching e del traffico, ripristino dopo
> un blackout e adozione da un controller UniFi vero. **Tutto quello che è stato provato
> funziona.** È un solo esemplare; i pochi punti non confermati sono elencati in
> [firmware/README.md](firmware/README.md) (in inglese). Per scriverlo bisogna cancellare
> il chip, e il firmware di fabbrica non è leggibile: una volta cancellato è **perso per
> sempre**. Lo si fa a proprio rischio.

## Cosa fa

Il traffico tra le porte lo gestiscono due Realtek RTL8367S e il PoE un controllore a
parte: entrambi continuano a funzionare mentre questo programma si riavvia.

| Ambito | Funzioni |
|---|---|
| Monitoraggio | cruscotto, watt e volt per porta, statistiche, tabella MAC, test del cavo |
| Porte | nomi, velocità, accensione, PoE acceso/spento/riavvio, limite di potenza totale |
| Switching | 8 VLAN, VLAN di gestione a scelta, aggregazione LACP e statica, IGMP/MLD snooping, jumbo frame, controllo di flusso, rilevamento anelli |
| Traffico | QoS, regole ACL, mirroring, isolamento, limiti di banda, tempeste, EEE |
| Gestione | pagina web, nome dello switch (DHCP, UniFi), aggiornamento dal browser; console seriale per password, rete e riavvio |
| UniFi | adozione come US8P150, provata sullo switch vero con un controller vero (Network 10.6.109) |

**Lingua:** tutta l'interfaccia (pagina web, console seriale e script seriale) è in
**inglese**, come il codice e la guida del firmware. Le note sulla piedinatura sono in italiano.

## L'interfaccia web

Schermate della demo, con dati simulati.

![Cruscotto: frontale, potenza e tensione PoE, grafici del traffico](docs/images/dashboard.jpg)

![Pagina VLAN con il tema scuro](docs/images/vlan.jpg)

![Pagina System: rete di gestione e password](docs/images/system.jpg)

## Sicurezza

La password non è conservata né spedita in chiaro: in flash c'è una chiave derivata
con sale, la pagina firma con quella ogni richiesta, le richieste ripetute vengono
rifiutate e i tentativi sbagliati rallentati. **Non c'è HTTPS** (non ci sta): chi può
alterare il traffico tra il PC e lo switch può ancora impadronirsi della pagina. Usa
una password lunga, tieni lo switch su una VLAN di gestione e non esporlo a Internet.

Il primo accesso è `admin` / `admin`, e viene subito chiesta una password nuova. Fai
quel primo cambio con un cavo diretto o dalla seriale.

## Hardware

| Componente | Ruolo |
|---|---|
| WCH CH579F (Cortex-M0, 250 KB di flash, 32 KB di RAM) | processore di gestione, esegue questo firmware |
| 2 × Realtek RTL8367S | le dieci porte |
| Realtek RTL8201F | collega il processore allo switch (10 Mbit/s) |
| controllore PoE separato | comandato con una seriale a 9600 baud |

Piedinatura e protocollo: [docs/gps208-pinout.md](docs/gps208-pinout.md).

## Compilazione

Lo script richiede Windows e due pacchetti non inclusi:

1. [xPack GNU Arm Embedded GCC](https://github.com/xpack-dev-tools/arm-none-eabi-gcc-xpack/releases),
   scompattato in modo che esista `tools/gcc/<versione>/bin/arm-none-eabi-gcc.exe`;
2. `CH579EVT.ZIP` di [WCH](https://www.wch-ic.com/downloads/CH579EVT_ZIP.html),
   scompattato in `tools/evt/` (deve esistere `tools/evt/EVT/EXAM/SRC`).

```powershell
python firmware/build.py
```

Produce `firmware/build/gps208.hex` (recupero e programma, per la seriale) e
`gps208.bin` (solo il programma, per la pagina di aggiornamento). La compilazione non
tocca lo switch.

## Prove senza hardware

Le prove eseguono il firmware compilato in un piccolo interprete Cortex-M0, con chip
switch, controllore PoE, rete e controller UniFi simulati. Durano diversi minuti.

```powershell
pip install cryptography
```
```powershell
python tools/test/test_fw.py
```

Per vedere la pagina con dati inventati su `http://localhost:8208`:

```powershell
python tools/test/serve.py
```

## Scrittura sul chip, uso e limiti

Leggi per intero [firmware/README.md](firmware/README.md) (in inglese) prima di toccare
lo switch: procedura di scrittura, primo avvio, numerazione delle porte, comandi
seriali, sicurezza, limiti e le cose non ancora confermate sull'hardware.

## Cartelle

| Percorso | Contenuto |
|---|---|
| `firmware/src` | programma e recupero |
| `firmware/web` | la pagina web |
| `firmware/unifi` | agente UniFi |
| `firmware/wch` | libreria di rete e driver WCH |
| `tools/test` | interprete, finto switch e prove |
| `scripts` | PowerShell: configurazione dalla seriale, strumenti in sola lettura per bootloader e PoE |
| `docs` | piedinatura e protocollo |

## Crediti e licenze

Il progetto è pubblicato con [licenza MIT](LICENSE), con queste eccezioni: i file
elencati qui sotto mantengono le loro condizioni, e la foto dello switch appartiene al
suo proprietario.

- Agente UniFi adattato da [HoraFlex](https://github.com/msaifuddin/HoraFlex), licenza
  MIT ([testo](firmware/unifi/LICENSE-HoraFlex)).
- [RTLPlayground](https://github.com/hlyi/RTLPlayground),
  [rtl8367-controller](https://github.com/maxx-ukoo/rtl8367-controller) e
  [goodtop-unifi](https://github.com/Perkka2/goodtop-unifi) sono stati usati come
  riferimento.
- `firmware/wch` è © Nanjing Qinheng Microelectronics (WCH), da usare solo con i loro
  microcontrollori, come scritto nei file (`eth_driver.c` è modificato).

Questo progetto non è affiliato al produttore dello switch, a WCH, a Realtek o a
Ubiquiti. UniFi è un marchio di Ubiquiti.
