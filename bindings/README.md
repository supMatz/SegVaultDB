# Binding in-process (EC1)

Il motore SegVault dentro il processo dell'applicazione, senza server né rete, al posto di SQLite.
Tutti usano `libsegvault.so` (`make so`, header `src/bridge/embed.h`): cinque funzioni C che prendono SQL e parametri JSON
e restituiscono lo stesso JSON della `/query` HTTP.

| Linguaggio | File | Come |
|---|---|---|
| Python 3 | `python/segvault_local.py` | `ctypes` + `json`, nessuna dipendenza; la .so si cerca in `$SEGVAULT_LIB`, accanto al file, poi nel sistema |
| Node | `node/index.js` + `node/addon.c` | addon N-API: `make bindings/node/segvault.node` (serve `node_api.h`) |
| .NET | `dotnet/SegVaultLocal.cs` | P/Invoke + `System.Text.Json`; **non provato** (nessun SDK dotnet qui) |

Parametri: `?` con un array, `:nome` con un oggetto. Database corrente e transazione restano tra una chiamata e l'altra.
Interi oltre 2^53 arrivano come stringhe. Una sola connessione per processo, da un thread alla volta; dopo la chiusura il motore
non si riapre nello stesso processo. Un solo processo alla volta su una cartella di dati.

Prove: `make test-embed` (Python e, se c'è `node_api.h`, Node).
