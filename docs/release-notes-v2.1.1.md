# SegVault 2.1.1

**Pronto per la produzione.** Il server si installa con i pacchetti deb e rpm (servizio systemd con utente dinamico),
con Scoop e winget su Windows, da AUR su Arch e come immagine `ghcr.io/supmatz/segvault` per Docker, Podman e
Kubernetes. Le probe `/api/v1/healthz` e `/api/v1/readyz` dicono se il server è vivo e pronto.

**Backup verificabili e query lente.** `segvault-server --verify-backup DIR` apre un backup su una copia temporanea e
controlla ogni tabella. `--slow-log FILE` scrive le query lente nel formato del slow log di MySQL, che leggono
`mysqldumpslow` e `pt-query-digest`.

**Aggiornamento dall'app.** È la prima release dopo la 2.1.0: *Aiuto > Aggiorna SegVault* la scarica, ne verifica lo
SHA-256 e sostituisce l'app e il server, se il server è nella stessa cartella dell'app.

**Dati:** il catalogo resta alla versione 10, come la 2.0.0: nessuna conversione.

## Novità

- **Pacchetti (PD3).** `make packages` fa due deb: `segvault-server` (solo il server e il servizio systemd) e `segvault`
  (l'app con la voce di menu e l'icona). Fa anche gli rpm, il manifest di Scoop e quelli di winget, e la release li
  allega. Il servizio è `packaging/linux/segvault.service`: utente dinamico, dati in `/var/lib/segvault`, MySQL sulla
  porta 3306. La CI installa il deb su Ubuntu e l'rpm su Fedora, poi controlla `/healthz`.
- **Container (PD6).** `Dockerfile` su Debian slim: gira con l'utente 10001, ha il volume `/data` e un
  `HEALTHCHECK` su `/readyz`. Un esempio per Kubernetes è in `docs/kubernetes/segvault.yaml`.
  `SEGVAULT_ROOT_PASSWORD` imposta la password di root e permette di ascoltare in rete.
  `SEGVAULT_ROOT_PASSWORD_FILE` e `SEGVAULT_TOKEN_FILE` leggono i segreti da un file. Se il file manca, il server si
  ferma con il codice 2.
- **Probe.** `/api/v1/healthz` risponde come `/health`. `/api/v1/readyz` risponde 503 in tre casi: il motore è chiuso,
  il listener MySQL richiesto non è acceso, o il server si sta fermando. Nessuna delle due chiede il token.
- **Verifica dei backup (PD2).** `segvault-server --verify-backup DIR` apre i dati come all'avvio, su una copia, e fa
  CHECK TABLE di ogni tabella. Il backup non cambia. Esce con 0 se è integro, con 1 se trova problemi e con 2 se non
  si apre.
- **Registro delle query lente.** `--slow-log FILE` registra le query MySQL e REST che durano almeno
  `--long-query-time SEC` secondi (predefinito 1, 0 = tutte). Le contano `SHOW STATUS LIKE 'Slow_queries'`,
  `COM_STATISTICS` e `/metrics` (`segvault_slow_queries_total`).
- **Affidabilità (PD5).** `docs/reliability.md` elenca i guasti iniettati nel log e nei dati, con i risultati. Una nuova
  prova in `test_durability` simula una caduta di corrente: le scritture non confermate vengono riordinate e strappate
  a settori da 512 byte, con `synchronous` FULL e NORMAL. Su 528 giri non c'è stato nessun errore.

## Correzioni

- **Sicurezza.** Con `--no-auth` su un indirizzo di rete, un altro computer poteva usare l'API HTTP senza credenziali.
  Ora, con la sola password di root e senza `--token`, l'API la chiede sempre a un client non locale.
- Il dump di un database che non esiste (`segvault-server DIR --dump DB FILE` o dall'app) diceva "out of memory".
  Ora dice "unknown database".

## Limiti noti

- L'aggiornamento dall'app sostituisce il server solo se è nella stessa cartella dell'app. Un'installazione da
  pacchetto (deb, rpm, Scoop, winget, AUR) si aggiorna con il suo gestore di pacchetti.
- Il lavoro che resta è in [TODO.md](../TODO.md).

L'elenco completo è in [CHANGELOG.md](../CHANGELOG.md).
