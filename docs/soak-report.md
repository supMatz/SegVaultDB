# Prova di durata con arresti brutali (P3.15)

Strumento: `bench/soak.c` (`make bench_soak segvault-server`). Questo rapporto descrive la prima prova lunga, fatta
il 5-6 dicembre 2026 su un portatile di sviluppo (Linux, dati in una cartella temporanea). **Non è ancora la prova
prevista da P3.15** (8 ore, 100 milioni di righe, macchina dedicata): è la versione corta, che è servita a trovare
due problemi gravi e a misurare la durabilità.

## Comando

```sh
make bench_soak segvault-server
./bench_soak ./segvault-server /percorso/dati --minutes 30 --rows 2000000 --kill-min 45 --kill-max 120 --csv soak.csv
```

## Carico

- server con `synchronous = FULL` (ogni COMMIT su disco prima della risposta), cache di 256 MB;
- tabella `big` da 2 milioni di righe (caricata in 4 s), `acct` (1 000 conti, saldo totale fisso), `ledger`
  (inserimenti numerati per client), `side` (50 000 righe, bersaglio delle DDL);
- 8 thread di trasferimenti fra conti in transazione, 8 thread di INSERT in autocommit (un client ciascuno),
  12 thread di letture (indice + ORDER BY LIMIT, join con GROUP BY, intervalli, somma dei saldi, top-N e scansioni su
  `big`), una scansione lunga continua, una DDL ogni 20 s (CREATE / DROP INDEX, UPDATE, ADD / DROP COLUMN);
- ~160 connessioni quasi ferme che fanno `SELECT 1` a turno (come i pool di PHP);
- un SIGKILL al server ogni 45-120 s, nel mezzo del carico; poi riavvio e controlli prima di riprendere.

## Controlli dopo ogni riavvio

| Invariante | Cosa dimostra |
|---|---|
| `SUM(bal)` = 1 000 000 e 1 000 conti (anche letta durante il carico) | nessun trasferimento applicato a metà, né visto a metà da una lettura |
| per ogni client: righe = ultimo numero, ultimo numero = ultimo INSERT confermato (o quello in volo al SIGKILL) | nessun COMMIT confermato perso, nessun buco |
| conteggio per indice = conteggio per scansione (`cid = x` contro `cid + 0 = x`, `side.p`) | indici coerenti con la tabella |
| `big` e `side` con le righe giuste | nessuna riga persa nelle tabelle grandi o toccate da DDL interrotte |

## Risultati della prova di 30 minuti

- **22 SIGKILL, 0 violazioni.** 439 702 INSERT confermati verificati uno per uno (nessuno perso, nessun buco), somma
  dei saldi sempre esatta, indici sempre uguali alla scansione.
- **Recupero dopo un SIGKILL:** medio 188 ms, massimo 597 ms (porta MySQL di nuovo aperta).
- **File:** da 179 a 303 MB (con `ledger` cresciuta a 440 000 righe).
- **Memoria del server:** dopo ogni riavvio parte da 230-290 MB e in circa un minuto sale a 800-900 MB. Non è una
  perdita (a ogni riavvio torna giù), ma è troppo: dopo un arresto brutale gli alberi degli indici su disco non sono
  considerati affidabili e ogni indice usato si ricostruisce in memoria leggendo tutta la tabella (2 milioni di righe
  di `big`, le tre chiavi di `ledger`). Nei primi secondi dopo un riavvio le scritture quasi si fermano per lo stesso
  motivo. **È il caso di P1.15** (alberi su disco aggiornati dalle scritture e affidabili anche dopo un crash).
- **Latenze:** i trasferimenti restano a p50 3-5 ms. Il join del carico conta tutte le righe di `ledger`, quindi il
  suo costo cresce con la tabella (p50 da 31 a 795 ms in 30 minuti): atteso per quella query. Le letture lunghe su
  `big` (top-N, scansioni) stanno a 1-2 s perché cedono il motore agli scrittori.

Il CSV della prova ha una riga ogni 10 s con RSS, dimensione dei file e per ogni tipo di operazione numero, errori,
conflitti (1213 / 1205, ritentati), p50 e p99.

## Problemi trovati con lo strumento (già corretti)

1. **Le scritture si mettevano in fila dietro le letture lunghe.** `db_set_user`, chiamata dal server prima di ogni
   statement non di sola lettura, entrava nel motore come "non sicura": aspettava che finissero tutte le letture
   sospese e intanto nessuna lettura poteva cedere. Con 12 letture da 17 ms: 124 trasferimenti in 10 s invece di
   147 000. Ora ingresso sicuro: 77 968. Test: `tests/test_server.c` (100 UPDATE accanto a 4 scansioni: prima 4,8 s).
2. **INSERT in autocommit fermati dalle SELECT sulla stessa tabella.** Una lettura parallela che trovava la tabella
   tenuta da uno statement in autocommit (un INSERT che aspetta l'fsync del COMMIT) passava alla via normale, con il
   motore in esclusiva e un lock S che fermava gli INSERT seguenti: 374 in 10 s invece di 35 000. Ora la lettura
   aspetta fuori dal motore che i lock cambino e riprova (8 124).

Come sono stati trovati: `--mix` (quanti thread per tipo) e `--read-kind` (un solo tipo di lettura) per isolare la
combinazione, poi il server avviato sotto gdb (`./bench_soak - DIR ...` usa un server già avviato) con gli stack di
tutti i thread campionati durante il blocco.

## Cosa manca per chiudere P3.15

- la prova da 8 ore con 100 milioni di righe (~20 GB) su una macchina dedicata, da rifare prima di ogni release
  grande, con RSS e p99 stabili dopo il riscaldamento;
- la memoria dopo un crash (P1.15) e l'attesa delle letture dietro agli INSERT in autocommit (modifiche registrate
  anche per gli statement senza transazione), che questa prova ha mostrato.
