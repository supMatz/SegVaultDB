# Pannello dei siti nella GUI — progetto (2026-12-06)

## Perché

L'utente vuole che creare un sito e aprirlo sia questione di un clic, con bottoni e controlli grafici, invece di
cartelle create a mano e righe scritte in `server.ini`. È l'area 4 dell'ordine di lavoro in `TODO.md` e assorbe le parti
GUI di P4.7 (versione di PHP per sito), P4.9 (Quick App: qui solo i modelli offline), P4.22 (porte) e P4.14 (posta: solo
il collegamento dalla scheda del sito).

## Com'è oggi

- Il pannello Server (`src/widgets/server_view.c`) ha una colonna di interruttori (porta, accesso, token, PHP, MySQL,
  HTTPS, posta, cartella web) e due schede: registro delle richieste e Monitor.
- Ogni sottocartella della cartella web risponde da sola come `NOME.localhost` (risolta a ogni richiesta, senza
  riavvio: `src/server/web.c`); una cartella con `public/` (Laravel) serve `public/`.
- Siti con nome, dev server e versione di PHP per sito si danno solo scrivendo in `server.ini` (`site.NOME=percorso` o
  `site.NOME=http://127.0.0.1:5173`, `site_php.NOME=8.3`), oppure con il file `.php-version` nella cartella del sito.
- Nessuna vista dei siti, nessuna procedura di creazione. Il registro delle richieste non sa a quale sito appartiene
  una richiesta.

## Obiettivi

1. Una scheda **Sites** nel pannello Server, prima e predefinita, con una scheda grafica per ogni sito.
2. Una procedura guidata **New site** in tre passi che crea il sito, ed eventualmente il suo database, con un clic finale.
3. Per ogni sito, bottoni per le azioni frequenti: aprire nel browser (http e https), aprire la cartella, vedere le sue
   richieste, cambiare la versione di PHP, togliere il sito dall'elenco.

## Fuori da questo lavoro

- Modelli che scaricano dalla rete (WordPress, Laravel, Symfony): secondo passo, solo se l'utente lo chiede (deciso
  il 2026-12-06).
- Domini `.test` / file hosts: servono permessi di amministratore; si usa `.localhost`, che i browser risolvono da soli.
- Traduzione della GUI in italiano: è una voce a parte del TODO; i testi del pannello restano in inglese come il resto.
- Casella di posta per sito (P4.14, bloccata lato server).

## Da evitare (sarebbe un fallimento anche se "funziona")

- Cancellare file dell'utente: "Remove" toglie il sito dall'elenco (riga di `server.ini`), non cancella mai una cartella.
- Una procedura che lascia le cose a metà: se un passo fallisce (cartella non scrivibile, database già esistente), niente
  viene creato o quello che è stato creato viene tolto, e l'errore dice cosa fare.
- Password del database mostrate in chiaro nella scheda o nel registro: si copiano con un bottone.
- Traffico verso l'esterno.
- Bloccare la finestra: creare database e scrivere file passa da `ui_call` (thread con il riquadro di attesa).

## Approcci considerati

1. **Scheda Sites nel pannello Server (scelto).** Una terza scheda accanto a Requests e Monitor; la colonna degli
   interruttori resta com'è. Riusa disegno, eventi, avvio e riavvio del server già presenti.
2. **Una pagina nuova della finestra (come Editor e Server).** Più spazio, ma separa i siti dal server che li serve e
   duplica la barra in alto e lo stato del server.
3. **Pagina web nel cruscotto (`segvault.localhost`).** Funzionerebbe anche senza GUI, ma l'utente ha chiesto bottoni
   nella GUI; il cruscotto può seguire più avanti con lo stesso modello dei dati.

## Il progetto

### Modello dei dati (nuovo modulo senza grafica: `src/app/sites.c` / `sites.h`)

Un elenco di `SiteInfo { name, kind (FOLDER | NAMED_FOLDER | PROXY), path_or_target, php ("" = predefinita),
php_source (FILE | INI | DEFAULT), db (dal file .env del sito: DB_DATABASE, "" se assente), has_public }` costruito da:
- le sottocartelle della cartella web (non nascoste, nome valido come etichetta DNS: stesse regole del server);
- le righe `site.NOME=` di `server.ini`.

Funzioni (testabili senza finestra, `tests/test_sites.c`):
- `sites_list(web_dir, ini_path, out)`.
- `site_create(req, err)`: crea secondo il modello (sotto); scrive i file in modo atomico; in caso di errore toglie
  quello che ha creato.
- `site_set_php(site, version)`: cartella nella cartella web → file `.php-version`; sito di `server.ini` → riga
  `site_php.NOME=`.
- `site_remove(name)`: solo siti di `server.ini` (riga tolta, anche `site_php.NOME`); per le cartelle della cartella web
  il bottone non c'è (si apre la cartella).
- Lettura e riscrittura di `server.ini` riusano la logica atomica del pannello (`web_save`, che oggi conserva le righe
  che non conosce); va spostata in `src/app/` con questo modulo.

### Modelli della procedura (tutti offline)

| Modello | Cosa crea |
|---|---|
| Static site | cartella `WEB/NOME` con `index.html` (pagina di benvenuto con il nome del sito) |
| PHP app | cartella `WEB/NOME` con `index.php` che mostra versione di PHP e, se c'è un database, prova la connessione con PDO leggendo `.env` |
| Existing folder | riga `site.NOME=CARTELLA` in `server.ini` (la cartella scelta con la finestra Sfoglia già presente) |
| Dev server | riga `site.NOME=http://127.0.0.1:PORTA` (porta proposta 5173) e, se indicato, il comando da tenere in vita (`proc`) |

`WEB` è la cartella web impostata; se non c'è, la procedura propone `~/SegVault/www` (Windows `%USERPROFILE%\SegVault\www`),
modificabile, e la imposta.

### Database (passo 3, facoltativo, non per Dev server)

Casella "Create a database": nome (proposto = nome del sito, solo `[a-z0-9_]`), utente (uguale), password generata (16
caratteri casuali). Crea con le funzioni tipizzate di `db_api.h`: `CREATE DATABASE` (via `db_execute` con nome quotato),
`db_user_create`, `db_grant(utente, ALL, db, NULL)`. Scrive `.env` nella cartella del sito (`DB_CONNECTION=mysql`,
`DB_HOST=127.0.0.1`, `DB_PORT` = porta MySQL del pannello, `DB_DATABASE`, `DB_USERNAME`, `DB_PASSWORD`), solo se il file
non esiste già (altrimenti mostra i valori da copiare). Se il protocollo MySQL è spento lo accende (con il consenso
scritto nel passo: "MySQL protocol will be turned on, port 3306").

### Interfaccia

Scheda Sites (area a destra della colonna degli interruttori): griglia di schede da ~300×150 px che si adatta alla
larghezza, scorrimento con la rotella, una scheda "+ New site" sempre prima.

```
 SITES  REQUESTS  MONITOR
 ┌ blog.localhost ─────────────┐ ┌ shop.localhost ─────────────┐ ┌──────────────┐
 │ ~/SegVault/www/blog          │ │ → 127.0.0.1:5173 (dev)      │ │      +       │
 │ PHP 8.3 ▾   DB blog  HTTPS   │ │                             │ │   New site   │
 │ [Open] [Folder] [Requests] … │ │ [Open] [Requests] [Remove]  │ └──────────────┘
 └──────────────────────────────┘ └─────────────────────────────┘
```

- **Open** apre `http://NOME.localhost:PORTA/` (con il server fermo prima lo avvia); se HTTPS è acceso compare anche
  **HTTPS**. **Folder** apre la cartella nel gestore dei file (`platform_open_url` con il percorso). **Requests** passa
  alla scheda Requests filtrata su quel sito. **PHP ▾** menu con le versioni trovate (`fcgi_find_php_versions`) e
  "Default". Il menu "…" contiene Copy URL, Copy DB password (se c'è `.env`), Remove (solo siti di `server.ini`).
- Procedura New site: riquadro sopra il pannello (come le altre finestre modali della GUI), tre passi con indicatore
  1-2-3, Back / Next / Create, Esc chiude. Passo 1: quattro riquadri grandi per il modello. Passo 2: nome (con anteprima
  dell'indirizzo e controllo in diretta: valido, non già usato), cartella o porta, versione di PHP. Passo 3: database
  (vedi sopra), riepilogo. Create: esegue, mostra l'esito con **Open site** e **Open folder**.
- Stato vuoto: senza siti la scheda mostra un invito con il bottone New site.

### Registro per sito (piccola modifica al server)

`SvLogEntry` riceve `site[48]` (il nome del sito della richiesta, "" per API / MySQL / posta). Serve al filtro
"Requests di questo sito" e a una colonna nel registro.

### Verifica

- `tests/test_sites.c`: elenco (cartelle, nomi non validi, righe di `server.ini`, `.env`, `.php-version`), creazione di
  ogni modello, annullamento dopo un errore, `set_php`, `remove` che conserva le altre righe.
- GUI: script `SEGVAULT_UI_SCRIPT` che apre la scheda, crea un sito per modello, fotografa ogni passo; le immagini si
  guardano prima di consegnare. Con il server acceso, `curl http://NOME.localhost:PORTA/` risponde 200.
- Build Linux e Windows, `make test`.

## Lasciato a chi costruisce

- Disposizione esatta, colori e misure (seguire il tema e i componenti esistenti: `ui_round_box`, `link_btn`,
  `segmented`).
- Come dividere il codice nuovo della GUI (probabile `src/widgets/sites_view.c` per non far crescere `server_view.c`).

## Scelte mie (da controllare leggendo)

- Modello PHP app con PHP spento: la procedura lo accende, scritto nel passo ("PHP will be turned on"), come per MySQL.
- Dopo la creazione di un sito di `server.ini` (Existing folder, Dev server) il server si riavvia da solo, come già fa il
  pannello quando cambia un'opzione; i siti nella cartella web rispondono subito, senza riavvio.
- Regole del nome: quelle del server per le etichette (lettere minuscole, cifre, trattino, al massimo 63); un nome già
  usato da una cartella o da una riga di `server.ini` non si accetta.
- Il comando del dev server (`proc`) parte solo se il server ammette i processi; la GUI li ammette per i siti creati da
  lei (sono comandi scritti dall'utente sullo stesso computer).
- Indirizzo nelle schede: `http://NOME.localhost:PORTA/` con la porta del pannello; i siti si vedono anche a server
  fermo, Open lo avvia.

## Aggiunta (2026-12-06, chiesta dall'utente): WordPress e Laravel

- **WordPress:** `https://wordpress.org/latest.tar.gz` scaricato con il `curl` di sistema (anche Windows 10+), SHA-1 confrontato
  con `latest.tar.gz.sha1` (stesso sito, HTTPS), estratto con `tar` nella cartella del sito; database sempre creato;
  `wp-config.php` dal campione con nome, utente, password, `DB_HOST` = `127.0.0.1:PORTA` e le otto chiavi casuali. Niente `.env`.
- **Laravel:** solo se `composer` è nel `PATH` (altrimenti il riquadro lo dice ed è spento): `composer create-project
  --no-interaction --prefer-dist laravel/laravel NOME` nella cartella web; con il database, le righe `DB_*` del `.env`
  di Laravel riscritte (file privato). Il server serve già `public/`.
- In entrambi: se qualcosa fallisce la cartella del sito, creata in questa operazione, viene tolta per intero; il
  riepilogo dice che il modello scarica dalla rete. I test usano un archivio locale e un `composer` finto (niente rete).
- Difetti minori corretti: un clic fuori dalla procedura non la chiude; Open con il server che non parte mostra
  l'errore invece di aprire il browser.
