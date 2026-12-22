# SegVault per VS Code

Explorer dei database e esecuzione delle query su un `segvault-server` (API HTTP/JSON, `/api/v1/query`).

- Pannello **SegVault** nell'Explorer: database → tabelle e viste → colonne (tipo, chiave primaria).
- **Run query** (`Ctrl+Enter` / `Cmd+Enter` in un file `.sql`): esegue la selezione, o tutto il file.
  I risultati si aprono in una tabella accanto all'editor; un errore segna la riga giusta del file.
- **Select top 100** su una tabella, **New query** su un database.

## Installare

Non è ancora sul marketplace. Dalla cartella del repository:

```sh
ln -s "$PWD/editors/vscode" ~/.vscode/extensions/segvault     # o copiare la cartella
# oppure un pacchetto .vsix:
cd editors/vscode && npx @vscode/vsce package && code --install-extension segvault-*.vsix
```

Poi riavviare VS Code.

## Impostazioni

| Impostazione | Predefinito | |
|---|---|---|
| `segvault.url` | `http://127.0.0.1:8484` | indirizzo del server |
| `segvault.apiPrefix` | `/api/v1` | prefisso dell'API |
| `segvault.database` | *(vuoto)* | database usato dalle query senza `USE` |

Il token (`segvault-server --token ...`) si imposta con il comando **SegVault: Set token** e resta nel
portachiavi di VS Code (SecretStorage), non nelle impostazioni.

Limite: si vedono le prime 5000 righe di ogni risultato.

## Prove

`make test-vscode` avvia un `segvault-server` su una porta libera e prova `lib.js` e i comandi
dell'estensione con un modulo `vscode` finto (non serve VS Code installato).
