# GPS208 V6 (SPB-SR078-F020-12): chip di controllo, probabile CH579F

Pin 1 al puntino, numerazione antioraria.

| Pin | CH579F | Collegato a | Stato |
|---|---|---|---|
| 1, 2 | PA11, PA10 | l'altro RTL8367S, tramite due resistenze | misurato |
| 3, 4 | VDCID, VSW | induttanza | misurato |
| 5 | VIO33 | 3,3 V | misurato |
| 6, 7 | RXD1, TXD1 | seriale a 4 fori, 115200 | misurato |
| 8-11 | ER+, ER-, ET+, ET- | pin 8, 6, 3, 1 del trasformatore LH16111SN, poi RTL8201F (prese centrali: presumibilmente pin 2 e 7) | misurato |
| 12, 13 | PB11, PB10 (D+, D- USB, usabili anche come GPIO) | connettore a 3 fori = USB del bootloader (col pin 17 a massa all'accensione il PC vede un "dispositivo sconosciuto") | provato; il collegamento non si completa, forse per la mancanza del quarzo |
| 14, 15 | PB7, PB4 (GPIO) | secondo RTL8367S; verso U4 solo tramite due resistenze non montate | misurato |
| 16 | PB23 | U7 (RTL8201F) e piazzola; ipotesi: MDC | misurato |
| 17 | PB22 | U7 (RTL8201F) e piazzola; ipotesi: MDIO. E' l'ingresso bootloader: tirarlo a massa con circa 220 ohm prima di accendere | misurato; bootloader attivo, ha risposto sulla seriale |
| 18, 19 | quarzo 32 MHz | non collegati | visto in foto |
| 20 | VINTA | riferimento interno: misurati 1,04 V (datasheet 1,05 V) | misurato, conferma la famiglia CH579 |
| 22 | VDCIA | 3,3 V con condensatore | misurato |
| 21 | ANT | GND | misurato |
| 23, 24 | PA4/RXD3, PA5/TXD3 | U4 (controller PoE), seriale a 9600 baud; il chip di controllo invia il testo `read` + CR LF ogni 3 s | lettura e scrittura ascoltate |
| 25-28 | SPI | impronta flash vuota | misurato |

## Protocollo PoE (9600 8N1)

- Richiesta, pin 24, ogni 3 s: `read` + CR LF
- Risposta, pin 23: `0.0,0.0,0.0,0.0,0.0,0.0,0.0,0.0,2.9,fe` (38 caratteri, senza fine riga)
- Comando, pin 24: `write:XX` + CR LF, XX = maschera esadecimale delle porte attive, senza zeri iniziali (`write:e`, `write:0`). Bit 7 = porta 1, bit 6 = porta 2, ... bit 0 = porta 8 (confermato spegnendo le porte 1-8 e riaccendendo 8 e 7 dal cloud).
- Campi della risposta: 8 valori = watt per porta, in ordine inverso rispetto alla maschera: il primo e' la porta 8, l'ultimo la porta 1 (visto con un carico nella presa 3: sesto valore); nono = tensione PoE in volt (53.7 con la rete, il cloud mostra 54; 2.9 a 3,3 V da banco); decimo = maschera delle porte attive (es. `ff`). Non c'e' fine riga: in un terminale la maschera si attacca alla risposta successiva.

## Seriale a 4 fori

Foro 1 GND, 2 ingresso della scheda (pin 6), 3 uscita della scheda (pin 7), 4 VCC (da confermare col pin 5).

Il TX dell'adattatore collegato diretto alimenta il chip a switch spento (misurati 1,89 V sul pin 5). Rimedio che funziona: circa 10 kohm in serie sul TX.

## Bootloader (provato il 2026-12-27)

1. Alimentatore da banco 3,3 V, rete 230 V staccata.
2. Seriale collegata (massa foro 1, TX con 10 kohm al foro 2, RX foro 3), pin 17 a massa con 220 ohm.
3. Avviare `scripts/wch-id.ps1`, poi accendere. Risposta: chip `0x79`, tipo `0x13` (CH579), bootloader 2.90.
4. Con il chip nel bootloader: `scripts/wch-config.ps1` e `scripts/wch-dataflash.ps1` leggono configurazione e memoria dati.

Configurazione `0x50FFFF40`: bootloader attivo, programma non leggibile, reset esterno e debug disabilitati.

Copia della memoria dati (2 KB): `local/gps208-dataflash.bin` (mai pubblicata). Contiene identita' dell'apparato e quelle che sembrano chiavi e password: non condividerla.

Non cancellare il chip: il programma originale non si puo' rileggere.
