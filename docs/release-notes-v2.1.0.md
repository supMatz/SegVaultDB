# SegVault 2.1.0

**Siti in tempo reale.** Una pagina si iscrive alle tabelle con `GET /api/v1/live?tables=db.t1,db.t2` e riceve per
SSE le righe che un altro client ha confermato (operazione e chiave primaria), solo se ha SELECT su quelle tabelle.
`/api/v1/live.js` toglie con una dissolvenza gli elementi `data-sv-row` delle righe eliminate. Come usarlo: README,
"Siti in tempo reale".

**Lettori di schermo.** Orca e gli altri client AT-SPI su Linux, Narrator e UI Automation su Windows vedono pulsanti,
schede, campi, griglia e albero con il loro nome, li premono e possono scrivere nei campi. `SEGVAULT_A11Y=0` li spegne.

**Meno memoria, meno attese.** Join e `GROUP BY` su due tabelle più grandi della memoria vanno a passate: picco da 468
a 140 MB e da 481 a 305 MB su 1,5 M × 1,5 M righe. L'import di un dump da 2 GB scende da 182 a 118 MB. Le letture
aspettano meno durante `ALTER TABLE` (93 → 4,5 ms), `UPDATE` lunghi (75 → 22 ms) e `INSERT … SELECT` (100 → 23 ms).
Con la porta MySQL accesa il server a riposo usa 5,1 MB invece di 11,3, e fermo da un minuto restituisce la cache.

**Dati:** il catalogo resta alla versione 10, come la 2.0.0: nessuna conversione.

## Novità

- **Condividi su Internet dalla scheda del sito (U6).** Se cloudflared manca l'app lo scarica (verificato con lo
  SHA-256 pubblicato, senza diritti di amministratore); l'indirizzo va negli appunti quando il tunnel è collegato.
- **"Usa NOME.test" (U5)** aggiunge il nome al file hosts con la password di amministratore.
- **Pulsante "Browse…" (U4)** per scegliere la cartella del sito.
- **Barra laterale del pannello Server** più larga, ridimensionabile e divisa in gruppi richiudibili.
- **Icone per i modelli di "Nuovo sito".**
- **Editor SQL veloce sui dump grandi:** un tasto su 13 MB passa da ~90 a ~4 ms.
- **Aggiornamento dall'app (U9):** all'avvio l'app controlla l'ultima release su GitHub; *Aiuto > Aggiorna SegVault*
  scarica gli eseguibili, verifica lo SHA-256 e li sostituisce (valgono al riavvio). `SEGVAULT_NO_UPDATE_CHECK=1` lo spegne.
- **Nuova icona di SegVault** negli eseguibili, nella finestra, nell'app e come favicon delle pagine web.
- **16 temi** (11 nuovi, fra cui nero OLED e due ad alto contrasto), con il nome tradotto; l'icona dei database e il
  logo prendono il colore d'accento del tema.
- **Selettore *Server | Database*** nella barra dei menu per passare dal pannello del server all'editor e ritorno.

## Correzioni

- Narrator e UI Automation su Windows sanno quale scheda è selezionata (pattern SelectionItem).
- Dopo aver selezionato una cella della griglia, un click nell'editor gli passa davvero il fuoco.
- I menu a tendina si allargano fino alla voce più lunga invece di farla uscire.
- Aprire SegVault una seconda volta sulla stessa cartella porta in primo piano la finestra già aperta.
- Chiudere la finestra durante uno statement lungo la toglie subito dallo schermo.
- `SHOW DATABASES` elenca anche `mysql`, `performance_schema` e `sys`, come MySQL.

## Limiti noti

- Gli eventi live vanno persi se il lettore resta indietro di oltre 512 eventi: arriva `event: reset` e la pagina
  ricarica i dati. Tabelle senza chiave primaria né UNIQUE mandano solo "tabella cambiata".
- Il lavoro che resta è in [TODO.md](../TODO.md).

L'elenco completo è in [CHANGELOG.md](../CHANGELOG.md).
