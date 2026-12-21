# Affidabilità: guasti iniettati nel log e nei dati (PD5)

Questo documento raccoglie le prove di affidabilità del motore. Ogni scenario dice cosa si rompe, cosa si
controlla dopo e quanti casi passano. Tutti i numeri vengono da `tests/test_durability.c`, compilato con
`-DSV_FAULT_INJECTION`: le chiamate `write`, `pwrite`, `fsync` e `pread` del motore passano da ganci che possono
farle fallire, fermare il processo o simulare un'interruzione di corrente. I conteggi (stampati dal test; "—" dove lo scenario è un caso unico o pochi casi fissi) sono di un giro locale del
21 dicembre 2026 (1 804 controlli, tutti superati, 61 s). La CI lo esegue a ogni push, normale e sotto TSan.

## Riprodurre

```sh
make test_durability
./test_durability                    # tutti gli scenari
SV_DUR_SEEDS=20 ./test_durability    # più disordini casuali per ogni punto di caduta (scenario 7d)
```

Il test lavora in una cartella temporanea e non tocca altri dati.

## Il modello della caduta di corrente

Quando la simulazione è attiva, ogni scrittura salva il contenuto che aveva il disco prima. Un `fsync` sullo
stesso file rende definitive le sue scritture. Alla k-esima scrittura il processo muore: niente flush e niente
distruttori, come con `kill -9`. Il processo genitore rimette poi il disco nello stato di un'interruzione vera:

- **seme 0**: resta solo ciò che un `fsync` aveva confermato;
- **seme ≠ 0** (dal PD5): delle scritture non confermate ne resta una metà circa, scelta a caso e applicata
  nell'ordine originale. Una su quattro di quelle sopra i 512 byte resta strappata: arrivano solo i primi settori
  da 512 byte. È il comportamento di un disco con la cache di scrittura, che riordina le scritture e perde le
  ultime.

Il modello non simula `rename` e `ftruncate` non confermati: quelle operazioni restano come sono state fatte.

## Scenari

| # | Guasto iniettato | Cosa si controlla | Casi |
|---|---|---|---|
| 1 | `fsync` del COMMIT che fallisce (EIO) | il COMMIT dà errore, il motore si ferma, dopo il riavvio la transazione non c'è | — |
| 2 | log pieno: `write` che fallisce durante una transazione | errore all'utente, nessuna riga a metà | — |
| 3 | arresto alla k-esima scrittura di un ROLLBACK | il recupero porta a termine il ROLLBACK | 4 punti |
| 4 | arresto alla k-esima scrittura del **recupero** stesso | un secondo recupero riparte e finisce | 17 punti |
| 4b | `pread` del log che fallisce durante il recupero | il motore non parte, log e dati restano intatti, il riavvio successivo riesce | — |
| 4g | un byte cambiato nel log | un record danneggiato non viene mai applicato; a metà log il recupero si ferma e lo dice, in fondo il record viene scartato | — |
| 4i | pagina dei dati scritta a metà (torn page) | il recupero la rimette dall'immagine salvata nel log | — |
| 5 | arresto con una transazione aperta in un'altra sessione | il log resta, le righe non confermate spariscono | — |
| 6 | pagina dei dati danneggiata | lo statement fallisce; mai un risultato con meno righe | — |
| 7 | catalogo o file utenti danneggiati | il motore non parte e non riscrive i file | — |
| 7b | caduta di corrente alla k-esima scrittura (carico misto) | resta tutto ciò che un `fsync` aveva confermato | 25 punti |
| 7c | caduta di corrente a **ogni** scrittura di 10 transazioni interlacciate su 3 sessioni | ogni COMMIT riuscito c'è, nessuna transazione a metà | 15 su 15, 0 errori |
| 7d | caduta di corrente con scritture **riordinate e strappate**, `synchronous` FULL e NORMAL | vedi sotto | 528 giri su 66 scritture, 0 errori |
| 7b' | l'N-esima allocazione di memoria fallisce, per ogni N del carico (avvio compreso) | errore pulito oppure riuscita, mai dati sbagliati o crash | 401 punti |
| 9 | caduta di corrente durante il DDL (record del catalogo nel log) | lo schema è quello di prima o di dopo, mai a metà | 34 punti, 0 errori |
| 10 | caduta di corrente nel checkpoint copy-on-write degli indici su disco | gli indici concordano con le righe | 236 punti |
| 10 | caduta di corrente nel recupero dopo `kill -9` con indici su disco | idem | 16 punti |
| 10 | caduta di corrente mentre si scrivono gli indici su disco | idem | 78 punti, 0 errori |
| 10b | caduta durante NEXTVAL | una sequenza non ripete un valore già dato | — |

### 7d: scritture riordinate (PD5)

Il carico usa 3 sessioni, ognuna con la sua tabella di 20 conti da 100 (somma 2 000). Le 24 transazioni sono
interlacciate un passo alla volta. Ognuna sposta un importo fra due conti della sua tabella e inserisce una riga
che la identifica (1000+t). Una su sei finisce in ROLLBACK. C'è un checkpoint ogni 8 KB di log, così il disordine
colpisce anche le pagine dei dati e non solo il log.

Per ogni punto di caduta k, da 1 fino alla fine del carico, si fanno il giro con seme 0 e quelli con 3 semi casuali.
Si ripete con `synchronous = FULL` e con `NORMAL`. Dopo il recupero si controlla che:

- il motore riparta;
- ogni tabella abbia ancora somma 2 000, cioè nessun trasferimento applicato a metà;
- nessuna transazione finita in ROLLBACK sia presente;
- con **FULL** ogni COMMIT che ha risposto OK sia presente;
- con **NORMAL** (che non fa `fsync` a ogni COMMIT) i COMMIT presenti siano un prefisso dell'ordine in cui hanno
  risposto: si possono perdere gli ultimi, non uno in mezzo;
- al più una transazione non riportata sia presente: quella il cui COMMIT era in corso al momento della caduta.

## Altre prove

- **Fuzz** (`.github/workflows/fuzz.yml`): ogni notte 20 bersagli girano 10 minuti ciascuno sotto ASan e UBSan.
  Fra i bersagli ci sono il lettore del log (`wal`), le pagine (`page`), il catalogo, il binlog e il confronto
  dell'SQL con SQLite (`diff`).
- **Arresti brutali sotto carico** (`docs/soak-report.md`): `bench/soak.c` manda SIGKILL al server ogni 45-120 s
  con 28 thread attivi e controlla le invarianti dopo ogni riavvio.
- **Backup**: `segvault-server --verify-backup DIR` apre una copia del backup come all'avvio e fa CHECK TABLE di
  ogni tabella (`tests/verify_backup.sh`).

## Limiti

- La caduta è simulata a livello di processo, non su un disco vero. Il modello copre il riordino e lo strappo delle
  scritture, ma non `rename` e `ftruncate` non confermati, né un disco che mente sull'`fsync`.
- Non è ancora una prova di tipo Jepsen su più nodi: la replica (PD1) non c'è ancora.
