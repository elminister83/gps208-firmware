# Firmware GPS208 (CH579F), versione 0.7.0

Sostituisce il programma del chip di gestione. Il traffico tra le porte e il PoE
li fanno i chip RTL8367S e il controllore U4: continuano a funzionare anche se
questo programma è fermo o si riavvia.

**Stato: provato solo in emulatore, mai scritto sul chip.**

## Password

È una sola, per la pagina e per la seriale. Quella di fabbrica è `admin`: al primo
accesso, da pagina o da seriale, si deve sceglierne un'altra (6–23 caratteri, senza
spazi né lettere accentate). Finché non è cambiata non si può fare nient'altro.

- Lo switch **non la conserva**: in flash c'è solo una chiave ricavata da essa
  (SHA-256 con sale, ripetuta 1000 volte). La pagina **non la spedisce**: ricava la
  stessa chiave nel browser e firma con quella ogni richiesta. Una richiesta
  registrata e rimandata viene rifiutata.
- Dopo 5 password sbagliate l'indirizzo che le prova aspetta 30 secondi, e ogni
  altro errore raddoppia la pausa (fino a 16 minuti). Dopo 30 errori in un minuto da
  indirizzi diversi aspettano tutti, tranne l'ultimo che era entrato. Sulla seriale,
  dopo 5 errori si prova una password al minuto (`recover` resta disponibile).
- Si cambia da System → Password, o dalla seriale con `password <nuova>`; il cambio
  è salvato subito.
- «Factory settings» e `defaults` la riportano ad `admin`.
- **Dimenticata:** nel primo minuto dall'accensione, scrivi `recover` alla richiesta
  `password:` della seriale. Torna `admin` e le altre impostazioni restano. Subito
  dopo scegline una nuova: fino ad allora chiunque in rete può farlo al posto tuo.

## Cosa fa

Pagina web (`http://indirizzo-dello-switch`, utente `admin`). La pagina e la seriale
sono in inglese; queste sono le schermate:

| Schermata | Contenuto |
|---|---|
| Dashboard | pannello delle porte, potenza e tensione PoE, grafici |
| PoE | watt per porta, accensione, riavvio del dispositivo, limite totale |
| Ports | nomi, velocità ammessa, accensione, dispositivi visti |
| Statistics | byte, pacchetti, errori |
| MAC table | indirizzi per porta, svuotamento |
| VLAN | fino a 8, con conferma entro 60 secondi |
| Links | rilevamento anelli, aggregazione (statica o LACP), jumbo frame, IGMP/MLD snooping, controllo di flusso |
| QoS | quattro code, a priorità stretta o a pesi; priorità di porta, 802.1p, DSCP |
| ACL rules | fino a 8: scarta, lascia passare o dai priorità, per MAC, EtherType, VLAN, IP, protocollo, porta |
| Cable test | interruzioni e cortocircuiti per coppia, con la distanza |
| Mirroring, Isolation, Bandwidth and storms, EEE saving | |
| UniFi | adozione da un controller come US8P150 |
| System | indirizzo di manutenzione, password, mappa delle porte, ripristino |
| Update | carica un nuovo `gps208.bin` dalla pagina |

## Aggiornamento e recupero

Non serve memoria esterna. Il file caricato dalla pagina finisce nella seconda metà
della flash, viene controllato e, al riavvio, copiato al posto del programma.

La copia la fa un piccolo programma di recupero nel primo KB (`src/boot.c`). Se la
corrente manca a metà, alla riaccensione la rifà da capo.

- **Copre:** un'installazione interrotta, da corrente mancata o riavvio.
- **Non copre:** un firmware difettoso che viene installato per intero e poi si blocca
  o perde la rete. In quel caso si riscrive dalla seriale.
- Il recupero non si aggiorna dalla pagina: se cambia `boot.c`, va riscritto dalla
  seriale.

| Due file, da non scambiare | |
|---|---|
| `firmware/build/gps208.hex` | recupero + programma: per la **seriale** |
| `firmware/build/gps208.bin` | solo il programma: per la **pagina web** |

La flash: `0x00000` recupero, `0x00400` programma (fino a 122 KB), `0x1EE00` file in
attesa, `0x3D800` richiesta di installazione, `0x3DA00` password, `0x3DC00` UniFi,
`0x3E000` impostazioni (due copie: se manca la corrente mentre salva, resta quella
precedente). Un aggiornamento che aggiunge impostazioni conserva quelle esistenti.

Spazio rimasto: circa 4,5 KB di flash e quasi niente RAM. Una funzione nuova che
tiene dati in memoria richiede di recuperarne altrove.

## Indirizzo MAC

È quello dell'etichetta, letto dalla memoria dati dove lo ha lasciato la fabbrica
(il firmware non la scrive). Se la memoria dati viene cancellata, usa quello
interno del CH579.

## Rete di gestione

DHCP di fabbrica (nome `gps208`); senza risposta in 30 secondi passa a
`192.168.1.20`. Senza VLAN attive la gestione risponde su tutte le porte.

**VLAN di gestione** (schermata VLAN, o `vlan mgmt 10` poi `vlan on` e `save`): con
le VLAN attive pagina e UniFi rispondono solo sulla VLAN scelta, senza tag sul
processore. La porta da cui li raggiungi deve far parte di quella VLAN (sull'uplink,
di solito con tag). Di fabbrica è la VLAN 1.

Dalla pagina ogni cambio è in prova:

- con indirizzo fisso, hai 60 secondi per collegarti a una porta della nuova VLAN e
  confermare;
- con il DHCP lo switch chiede un indirizzo sulla nuova VLAN: cercalo nel router,
  riapri la pagina, entra e conferma entro 3 minuti. Se lì nessun DHCP risponde, dopo
  30 secondi la gestione si riavvia e torna com'era.

Senza conferma torna tutto com'era. **Dalla seriale non c'è ritorno automatico**: se
la pagina sparisce, `vlan off` poi `save`.

Non c'è un filtro per indirizzo su chi può collegarsi: le regole ACL lasciano sempre
passare il traffico diretto allo switch.

## Sicurezza: cosa c'è e cosa no

C'è: password obbligatoria da cambiare, mai conservata né spedita in chiaro,
richieste firmate e non ripetibili, pause dopo i tentativi sbagliati, VLAN di
gestione, UniFi spento di fabbrica e cifrato dopo l'adozione, firmware caricato
coperto dalla firma della richiesta.

Manca **HTTPS** (non ci sta), e questo lascia scoperto:

- **Chi può alterare il traffico** tra il PC e lo switch può servire una pagina
  modificata che si prende la password. La firma difende da chi ascolta e ripete,
  non da chi si mette in mezzo.
- **Chi ascolta** vede stato e impostazioni, e da una richiesta firmata può provare
  password a tavolino: conta che sia **lunga** (12 caratteri o più, non una parola).
- **Il primo cambio** da `admin` si può decifrare ascoltando, perché `admin` è nota:
  fallo con il PC collegato direttamente allo switch, o dalla seriale.
- La chiave in flash non rivela la password, ma chi la leggesse dal chip potrebbe
  entrare in questo switch. Chi ha in mano lo switch può comunque azzerare la
  password dalla seriale.
- Il firmware **non è firmato dal produttore**: chi ha la password può installare
  qualunque cosa.
- La lunghezza minima della password la controllano la pagina e la seriale (lo
  switch, da web, riceve solo la chiave).
- Il chip non ha un generatore casuale: sale e numeri usa e getta vengono dai tempi
  di arrivo.
- Con UniFi acceso e non ancora adottato, chiunque in rete può fingersi il
  controller: è il comportamento normale dell'adozione.

Tienilo sulla VLAN di gestione e non esporlo a Internet.

## Funzioni nuove: limiti

- Aggregazione: da due a quattro porte tra le prime quattro di uno stesso chip
  (con la mappa presunta: frontali 1–4 oppure 5–8), un gruppo per chip. Gli uplink
  non si possono aggregare.
- LACP sul chip senza processore passa attraverso il collegamento interno: è la
  parte meno sicura senza hardware. Se la rete di gestione sparisce, dalla seriale
  `lag off` poi `save`.
- La priorità di porta e delle ACL vale tra porte dello stesso chip; tra i due chip
  servono i tag 802.1p o il DSCP.
- Rilevamento anelli: non spegne mai l'uplink; una porta spenta viene riprovata
  dopo 5 minuti.
- Test cavo: non sull'uplink; il collegamento della porta cade per qualche secondo.
- STP e LLDP non ci sono. Isolamento e mirroring valgono tra porte dello stesso
  chip.

## Con UniFi

| Dal controller | Effetto |
|---|---|
| porte, PoE, nomi, riavvio del dispositivo | applicati; i nomi compaiono anche sulla pagina |
| velocità e duplex fissati | applicati (sull'uplink solo auto e 1000) |
| indirizzo IP: DHCP o fisso | applicato; il chip di gestione si riavvia, traffico e PoE no |
| jumbo frame | applicato |
| protezione dagli anelli (su una porta qualsiasi) | accende il rilevamento, con spegnimento |
| aggregazione | gruppo LACP, se l'hardware può formarlo |
| controllo di flusso | applicato se il valore è riconosciuto (formato mai visto) |
| QoS, IGMP snooping, ACL, test cavo | **non arrivano**: si impostano dalla pagina o dalla seriale |
| VLAN | applicate, fino a 8; rifiutate se toglierebbero la gestione dall'uplink |
| VLAN di gestione | accettata se è la 1 o quella già impostata qui |

Quello che il controller invia prevale su quanto impostato a mano. I nomi delle
chiavi vengono dal progetto goodtop-unifi.

Le VLAN del controller **non hanno la conferma entro 60 secondi** che ha la pagina:
si applicano subito. Il firmware controlla solo che la VLAN di gestione resti
sull'uplink com'era.

Provato con un controller vero (Network 10.6.109), col firmware nell'emulatore:
adozione, porta spenta, PoE spento («shutdown»), riavvio PoE e nome della porta. Le
altre righe della tabella restano provate solo con il controller simulato.

## Configurazione dalla seriale

Tutto quello che si imposta dalla pagina si imposta anche dalla seriale a 4 fori
(115200 8N1). Un terminale qualsiasi va bene, oppure lo script:

```powershell
.\scripts\gps208-serial.ps1
```
```powershell
.\scripts\gps208-serial.ps1 -Save switch.txt
```
```powershell
.\scripts\gps208-serial.ps1 -Load switch.txt
```

Il file salvato è l'elenco dei comandi: si può leggere, modificare e caricare su un
altro switch. Non contiene la password né l'adozione UniFi. Se una riga viene
rifiutata, lo script lo dice e non salva.

| Cosa | Comandi |
|---|---|
| Vedere | `status`, `show config`, `vlan`, `mac`, `unifi` |
| Porte | `port 3 off`, `name 3 Cortile`, `speed 3 100` |
| PoE | `poe 3 on` / `off` / `cycle`, `limit 120`, `keep on` |
| VLAN | `vlan 10 untagged 1-4 tagged 9`, `vlan 10 name Telecamere`, `vlan mgmt 10`, `vlan on`, `vlan del 10`, `pvid 1 10` |
| Traffico | `mirror 3 1-2 rx`, `block 1 2,3`, `rate 6 100 50`, `storm 10 10 10`, `eee all` |
| Rete | `ip`, `mask`, `gw`, `dhcp on`, `uplink 9`, `password <nuova>` |
| UniFi | `unifi 192.168.1.9`, `unifi port 8080`, `unifi off`, `unifi forget` |
| Anelli, cavo | `loop off` / `report` / `block`, `cable 3`, `show features` |
| Collegamenti | `lag 1,2 static` / `lacp` / `passive`, `lag off`, `jumbo on`, `flow 1-8 off`, `igmp on` |
| QoS | `qos strict` / `weighted` / `off` (più `dot1p`, `dscp`), `prio 2 5` |
| ACL | `acl 1 drop ports 3 dip 10.0.0.0/8 proto tcp dport 80`, `acl 1 off` |
| Sistema | `save`, `modules`, `defaults`, `reboot`, `logout` |

Le modifiche valgono subito (le VLAN con `vlan on`), ma restano dopo un riavvio solo
con `save`; rete e UniFi cambiano al riavvio. Dalla seriale non serve confermare le
VLAN: se la pagina non risponde più, `vlan off` la riporta.

La seriale chiede la password (si vedono solo asterischi) e la richiede dopo 10 minuti
di inattività. Lo script la chiede all'avvio e alla fine fa `logout`. A switch
alimentato dalla rete e aperto, collega i fili prima di dare corrente, non toccare
l'interno e non collegare il VCC dell'adattatore.

## Compilare e provare

```powershell
python firmware/build.py
```
```powershell
python tools/test/test_fw.py
```
```powershell
python tools/test/serve.py
```

L'ultimo comando mostra la pagina su `http://localhost:8208` con dati inventati,
servita dal firmware vero dentro l'emulatore.

## Scrivere il chip (la prima volta)

**La cancellazione elimina per sempre il programma originale: non si può rileggere.**

1. Alimentatore da banco a 3,3 V, **rete 230 V staccata** (mai tutte e due).
2. Seriale a 4 fori: foro 1 GND, foro 2 TX dell'adattatore **con circa 10 kΩ in serie**,
   foro 3 RX dell'adattatore.
3. Pin 17 (PB22) a massa con circa 220 Ω, poi accendere.
4. WCHISPTool (dal sito WCH), serie CH57x / CH579, collegamento seriale, file
   `firmware/build/gps208.hex`.
5. Nelle opzioni: bootloader **attivo**, reset esterno e debug **disattivati** (come ora,
   configurazione `0x50FFFF40`), **non cancellare la DataFlash**.
6. Togliere il collegamento a massa del pin 17 e riaccendere.

Se qualcosa va storto si ripete da capo: il bootloader resta.

## Primo avvio, da fare con la seriale ancora collegata

Terminale a 115200 (o `scripts/gps208-serial.ps1`): password `admin`, poi quella nuova;
comando `help` per l'elenco.

1. `status`: devono comparire indirizzo, PoE e porte.
2. `probe`: i due switch devono rispondere con il loro identificativo.
3. Collegare il cavo di rete e aprire la pagina (DHCP; dopo 30 secondi senza risposta
   passa a `192.168.1.20`).
4. Collegare un dispositivo a una porta alla volta: controllare che sul cruscotto si
   accenda quella giusta (altrimenti System → Port map).
5. Controllare che i watt compaiano sulla porta giusta.
6. **Provare l'aggiornamento dalla pagina** ricaricando lo stesso `gps208.bin`,
   prima di richiudere lo switch.
7. Provare il recupero: cambiare qualcosa nel programma (per esempio `FW_VERSION`),
   ricompilare, caricarlo e togliere la corrente subito dopo la fine del trasferimento.
   Riaccendendo deve partire la versione nuova. Se non parte, si riscrive dalla seriale.

## Cose che solo l'hardware può confermare

- La rete con l'oscillatore interno (la scheda non ha il quarzo).
- Che la porta dello switch verso il RTL8201F funzioni senza essere configurata dal
  chip di gestione: è il rischio principale. Se la rete non va, resta la seriale.
- Il dialogo a due fili con i due RTL8367S e tutti i registri usati per VLAN,
  mirroring, banda e tabella MAC.
- Quali porte interne uniscono i due chip e il processore (per le VLAN).
- La nuova richiesta DHCP quando cambia la VLAN di gestione: usa la libreria di rete
  di WCH, che l'emulatore non esegue. Se fallisse, la gestione si riavvia dopo 30
  secondi e torna com'era.
- Il tempo del controllo password sulla seriale (stimato mezzo secondo).
- L'ordine dei watt e la corrispondenza delle porte.
- Il programma di recupero: ogni avvio passa da lì, comprese le interruzioni
  (interrupt). Se dopo la prima scrittura la seriale resta muta, sospettare questo.
- UniFi con un controller vero sullo switch vero.
- Anelli, test cavo (stati e distanze), jumbo, flusso, QoS, aggregazione, LACP, IGMP
  e ACL: i registri vengono dalle librerie Realtek e sono stati provati solo contro
  il finto switch.
- Che la scrittura del chip non cancelli la memoria dati con l'indirizzo MAC.

Comandi di emergenza sulla seriale (dopo la password): `vlan off` poi `save`; `defaults`
poi la nuova password, `save` e `reboot`.

## Cartelle

| | |
|---|---|
| `src/` | programma e recupero (`boot.c`) |
| `web/index.html` | pagina (compressa e inclusa alla compilazione) |
| `unifi/` | agente UniFi, adattato da HoraFlex (licenza MIT inclusa) |
| `wch/` | libreria di rete WCH |
| `../tools/test/` | emulatore, finto switch e prove |
