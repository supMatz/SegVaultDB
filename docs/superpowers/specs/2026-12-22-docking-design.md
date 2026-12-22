# Pannelli spostabili, linguette, scorrimento e minimappa dell'editor

Data: 2026-12-22. Disegno approvato dall'utente in conversazione; le linguette sono una sua scelta.
Dove c'è scritto "scelta mia" la decisione è dell'assistente e l'utente può correggerla.

## Intento

L'utente vuole decidere da solo dove stanno i pannelli (albero e chat), trascinandoli come in VS Code.
Vuole Learn fuori dalle schede della barra, acceso e spento dal menu Learn, e una piccola icona della chat all'estrema destra.
Nell'editor vuole una barra di scorrimento visibile quando il testo esce dalla vista, e una minimappa attivabile dalle Impostazioni.

## Obiettivi

1. Barra verticale dell'editor ben visibile, più una barra orizzontale per le righe lunghe.
2. Minimappa facoltativa (Impostazioni → Editor).
3. "Learn mode" come voce a spunta del menu Learn; le schede della barra diventano "SQL | Designer".
4. Icona della chat (fumetto) all'estrema destra della barra.
5. La chat diventa un pannello vero: restringe il centro invece di coprire l'editor.
6. Albero e chat si spostano trascinandoli su uno dei quattro lati, con zone evidenziate durante il trascinamento.
7. Pannelli sullo stesso lato diventano linguette, uno visibile alla volta.
8. Ogni lato si ridimensiona dal bordo interno; la disposizione si salva in settings.ini; Vista → "Reset layout".

## Non obiettivi

- Finestre staccate fuori dalla finestra principale.
- Spostare editor e risultati: restano al centro.
- Più gruppi per lato o divisioni annidate: un solo gruppo di linguette per lato.
- Il pannello Server: ha già la sua disposizione e resta com'è (scelta mia).
- La minimappa in altre caselle di testo: solo l'editor SQL principale.

## Anti-obiettivi (fallimento anche se funziona)

- Chi non tocca niente si ritrova una disposizione diversa (a parte chat come pannello e Learn spostato).
- Un pannello finisce in un posto da cui non si recupera: "Reset layout" deve sempre riportarlo.
- La minimappa rallenta la scrittura nei file grandi: disegna solo le righe che entrano nella striscia.
- Si rompono scorciatoie esistenti (Ctrl+Shift+A per la chat).

## Vincoli

- C con il toolkit del progetto (platform_*, widget). window.c ha 2918 righe su 3000: il codice nuovo va in `src/widgets/window_dock.c`.
- Al massimo 300 righe per funzione. Niente `%zu`. La CI fallisce su ogni warning; deve compilare anche con MinGW.
- Ogni stringa nuova ha la voce italiana in `src/app/i18n_it.inc`.
- Simboli piccoli disegnati con `ui_circle` / `platform_fill_rect`, mai con glifi (il font non li ha tutti).
- La piattaforma non ha trasparenze: niente riempimenti semitrasparenti.

## Approcci

**Pannelli sullo stesso lato**
- A. Linguette (stile VS Code): una riga di titoli in testa, si vede un pannello alla volta, il centro non perde spazio. **Scelta dell'utente.**
- B. Affiancati: entrambi visibili, ma il centro si restringe e servono più divisori.

**Modello della disposizione**
- A. Quattro lati fissi (sinistra, destra, sopra, sotto) con un gruppo di linguette per lato; il centro è quello che resta. Piccolo, facile da salvare e da provare. **Scelta mia.**
- B. Albero di divisioni annidate come negli IDE completi: molto più codice e più difficile da salvare, inutile con due pannelli.

**Minimappa**
- A. Riusare il lexer dell'editor con un modo "mini" del disegno dei token (blocchi colorati invece del testo): i colori della sintassi arrivano gratis. **Scelta mia.**
- B. Un disegnatore a parte: più codice senza vantaggi.

## Disegno

**1. Barre di scorrimento dell'editor.** Oggi la barra verticale esiste ma si vede appena (pollice di 4 px fuori dall'hover, binario solo in hover).
- La barra dell'editor ha il pollice sempre largo quanto la barra e il binario sempre disegnato quando il testo esce dalla vista. Un flag del widget lo attiva solo per l'editor (scelta mia: le altre barre non cambiano).
- Nuova barra orizzontale in fondo all'editor, in pixel: totale = riga più lunga, visibile = larghezza del testo. Compare solo quando serve. Shift+rotella e il cursore continuano a funzionare.

**2. Minimappa.** Impostazione `minimap` (vero/falso, spenta di base: l'utente ha chiesto "la possibilità").
- Striscia di circa 90 px tra il testo e la barra verticale; l'area del testo si restringe di conseguenza.
- Ogni riga è alta 2 px e ogni carattere largo circa 1 px: blocchi pieni nei colori della sintassi per le sequenze senza spazi.
- Se il testo è più alto della striscia, la minimappa scorre con l'editor così la zona visibile resta dentro.
- La zona visibile ha un riquadro: fondo un po' più chiaro e bordo sottile (niente trasparenze).
- Clic o trascinamento sulla minimappa porta la vista lì, centrata sulla riga indicata.

**3. Learn mode.** Nel menu Learn la voce a spunta "Learn mode" sostituisce "Open the Learn page".
- Spunta accesa: si vede la pagina Learn. Spenta: si torna a SQL.
- Le schede della barra diventano "SQL | Designer"; un clic su una delle due spegne Learn mode.
- Learn esce anche dal menu Vista, per non avere due comandi uguali (scelta mia).

**4. Icona della chat.** Fumetto disegnato, ultimo elemento a destra della barra, visibile in tutti i livelli compatti.
- Evidenziato quando la chat è aperta. Suggerimento: "Assistant chat (Ctrl+Shift+A)". Il clic apre e chiude la chat.

**5. Pannelli e linguette.** I pannelli sono Explorer (l'albero) e Assistant (la chat).
- Ogni pannello ha un lato. Ogni lato ha una misura (larghezza a sinistra e destra, altezza sopra e sotto) e una linguetta attiva.
- Un lato con un solo pannello mostra l'intestazione di oggi. Con due mostra le linguette; il clic cambia la linguetta attiva.
- Ordine fisso delle linguette: Explorer, poi Assistant (scelta mia: una chiave in meno da salvare).
- Sinistra e destra occupano tutta l'altezza sotto la barra; sopra e sotto solo la colonna centrale, come in VS Code (scelta mia).
- Misure minime: 170 px per l'albero, 280 per la chat, 120 per sopra e sotto. Il centro tiene almeno 420 px di larghezza; se la finestra è stretta i lati si restringono.
- Chat chiusa: la sua linguetta sparisce, e il lato sparisce se restava vuoto. Ctrl+Shift+A sulla chat aperta ma nascosta dietro un'altra linguetta la porta davanti; se è già davanti la chiude.

**6. Trascinamento.** Si trascina dall'intestazione o dalla linguetta; sotto i 6 px di movimento resta un clic.
- Durante il trascinamento compaiono quattro zone sui bordi dell'area sotto la barra. Quella sotto il cursore si evidenzia e mostra il rettangolo che il pannello occuperà.
- Rilascio su una zona: il pannello va su quel lato e diventa la linguetta attiva. Rilascio fuori da ogni zona, o Esc: annullato.

**7. Ridimensionamento.** Ogni lato si allarga o si stringe trascinando il suo bordo interno, al posto del bordo dell'albero e di quello della chat di oggi.

**8. Salvataggio e reset.** Nuova sezione "Layout" nelle Impostazioni, salvata in settings.ini come le altre.
- Righe: lato di Explorer e lato della chat (Left/Right/Top/Bottom), più le misure dei quattro lati.
- Stanno anche nella finestra delle Impostazioni, così il lato si può scegliere pure senza trascinare (scelta mia).
- La misura della destra prende il posto di `chat_width`, che non è ancora uscito in una release.
- Vista → "Reset layout" rimette i valori di base: Explorer a sinistra di 264 px, chat a destra di 400 px.

## Ordine di realizzazione

1. Barre di scorrimento dell'editor. 2. Minimappa e impostazione. 3. Learn mode e schede "SQL | Designer". 4. Icona della chat.
5. Chat come pannello e modello dei lati. 6. Trascinamento con zone. 7. Linguette. 8. Salvataggio e "Reset layout".

Ogni passo ha la sua voce nel CHANGELOG ("Non rilasciato"), test dove c'è logica e una schermata di controllo.
Il calcolo dei rettangoli dei lati è una funzione pura, provata da sola.

## Lasciato al costruttore

- Misure esatte delle zone, colori presi dal tema, la soglia esatta di trascinamento.
- Come si tiene in memoria la lunghezza della riga più lunga (va ricalcolata solo quando il testo cambia).
- Come si dividono le funzioni dentro `window_dock.c`.
