# SegVault 2.2.0

**Un assistente nell'app.** In *Impostazioni > Assistant* si collega il proprio modello: uno locale o un server
compatibile OpenAI (Ollama, LM Studio, vLLM, Qwen su `http://127.0.0.1:8000`), oppure Claude con una chiave o con
`ant auth login`. Nessun modello è scelto in partenza. La chat laterale (Ctrl+Shift+A, menu Query e Learn) vede
l'editor, la selezione, il Designer, la pagina Learn e lo stato del server, mai token, password o link admin. La
chiave sta in `assistant.key` (0600) e passa a curl da file, mai dalla riga di comando.

**Imparare l'SQL.** La pagina Learn è una terza scheda accanto a SQL editor e Designer, con i primi corsi in
`examples/`. La correzione spiega dove la risposta è sbagliata (colonne, righe in più o in meno), copre anche INSERT,
UPDATE, DELETE e DDL, e la modalità docente corregge un compito intero con i sigilli.

**Designer più leggibili.** In ER e UML le relazioni girano attorno alle tabelle con i ponti sugli incroci, in UML
partono dalla riga della colonna; *Arrange* affianca le parti scollegate dello schema senza sovrapposizioni.

**Più strumenti.** Query builder visuale nel Designer, diff tra schemi, client verso altri server MySQL/MariaDB,
*Explain step by step*, query salvate da condividere, database di esempio a un clic, errori SQL col punto esatto,
estensione VS Code, il tipo `VECTOR(N)` e un motore in-process per Python, Node e .NET.

**Prestazioni.** `LOAD DATA` circa il 23% più veloce, ROLLBACK senza scrittura del log, letture con molta meno memoria,
SUM e AVG di interi senza somma decimale per riga, indici sui percorsi JSON e sulle colonne calcolate.

**Aggiornamento dall'app.** *Aiuto > Aggiorna SegVault* scarica la 2.2.0, ne verifica lo SHA-256 e sostituisce l'app
e il server, se il server è nella stessa cartella dell'app.

**Dati:** il catalogo resta alla versione 10, come la 2.0.0: nessuna conversione.

## Novità

L'elenco completo è nel [CHANGELOG](../CHANGELOG.md), alla voce 2.2.0.
