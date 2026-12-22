-- ═══════════════════════════════════════════════════════════════════
--  Basi di Dati 1 — vincoli di integrità in azione
--  Prima esegui 01_universita.sql. Esegui le istruzioni una alla volta
--  con Ctrl+Enter: quelle marcate "errore atteso" violano un vincolo e
--  vengono rifiutate senza modificare nulla.
--  Poi apri la pagina Learn (Alt+L): ogni esercizio cambia i dati su una
--  copia del database, che poi si butta, e Check confronta lo stato finale
--  con la query "-- @check". Le soluzioni sono le righe "-- @expect".
-- ═══════════════════════════════════════════════════════════════════
-- @database universita
USE universita;

-- ── Vincoli di chiave ─────────────────────────────────────────────
-- errore atteso: chiave primaria duplicata
INSERT INTO studente VALUES (1001, 'Mario', 'Rossi', 'Pavia', 2024);

-- errore atteso: chiave primaria composta (studente, corso) duplicata
INSERT INTO esame VALUES (1001, 'BD1', '2025-01-10', 29, 0);

-- errore atteso: UNIQUE sul nome del dipartimento
INSERT INTO dipartimento VALUES ('DXXX', 'Matematica');

-- ── NOT NULL e CHECK ──────────────────────────────────────────────
-- errore atteso: NOT NULL
INSERT INTO studente (matricola, nome) VALUES (2000, 'Senza cognome');

-- errore atteso: CHECK voto_valido (voto fra 18 e 30)
INSERT INTO esame VALUES (1005, 'BD1', '2025-02-01', 31, 0);

-- errore atteso: CHECK lode_solo_30
INSERT INTO esame VALUES (1005, 'BD1', '2025-02-01', 28, 1);

-- ── Integrità referenziale ────────────────────────────────────────
-- errore atteso: lo studente 9999 non esiste
INSERT INTO esame VALUES (9999, 'BD1', '2025-02-01', 25, 0);

-- errore atteso: il corso XYZ non esiste
UPDATE esame SET corso = 'XYZ' WHERE studente = 1002 AND corso = 'BD1';

-- errore atteso: ON DELETE NO ACTION (predefinito) su esame.corso: BD1 ha degli esami
DELETE FROM corso WHERE codice = 'BD1';

-- errore atteso: una tabella riferita non si può eliminare
DROP TABLE corso;

-- ── Vincoli aggiunti e tolti dopo ─────────────────────────────────
-- i dati esistenti vengono controllati prima di aggiungere il vincolo
-- errore atteso: Giulia (1007) ha un anno di iscrizione ma nessuna città
ALTER TABLE studente ADD CONSTRAINT citta_nota CHECK (citta IS NOT NULL OR anno_iscrizione IS NULL);

-- nessuna coppia (nome, cognome) si ripete: il vincolo viene aggiunto
ALTER TABLE studente ADD CONSTRAINT nome_cognome_unici UNIQUE (nome, cognome);
SHOW CONSTRAINTS FROM studente;
ALTER TABLE studente DROP CONSTRAINT nome_cognome_unici;

-- ── Modifiche allo schema: ALTER TABLE ... COLUMN ─────────────────
-- errore atteso: una colonna NOT NULL senza DEFAULT non si può aggiungere a una tabella con righe
ALTER TABLE studente ADD COLUMN telefono VARCHAR(20) NOT NULL;

-- cambiare il tipo: ogni valore esistente viene convertito e controllato
-- errore atteso: "Esposito" non entra in 5 caratteri
ALTER TABLE studente ALTER COLUMN cognome TYPE VARCHAR(5);

-- errore atteso: ci sono studenti senza città
ALTER TABLE studente ALTER COLUMN citta SET NOT NULL;

-- errore atteso: la colonna fa parte della chiave primaria
ALTER TABLE esame DROP COLUMN corso;

-- lo schema completo, rigenerato dal catalogo
SHOW CREATE TABLE esame;

-- @exercise Inserisci lo studente 2001 Nuovo Iscritto senza città né anno: un CHECK su NULL è soddisfatto
-- @check SELECT * FROM studente WHERE matricola = 2001;
-- @expect INSERT INTO studente VALUES (2001, 'Nuovo', 'Iscritto', NULL, NULL);

-- @exercise Cancella lo studente 1008: ON DELETE CASCADE cancella anche i suoi esami
-- @check SELECT (SELECT COUNT(*) FROM studente WHERE matricola = 1008) AS studenti,
-- @check (SELECT COUNT(*) FROM esame WHERE studente = 1008) AS esami_di_1008;
-- @expect DELETE FROM studente WHERE matricola = 1008;

-- @exercise Cambia il codice del dipartimento DEIB in DINF: ON UPDATE CASCADE lo porta ai docenti
-- @check SELECT matricola, cognome, dipartimento FROM docente ORDER BY matricola;
-- @expect UPDATE dipartimento SET codice = 'DINF' WHERE codice = 'DEIB';

-- @exercise Cancella il dipartimento DFIS: ON DELETE SET NULL lascia i suoi docenti senza dipartimento
-- @check SELECT matricola, cognome, dipartimento, (SELECT COUNT(*) FROM dipartimento) AS dipartimenti
-- @check FROM docente ORDER BY matricola;
-- @expect DELETE FROM dipartimento WHERE codice = 'DFIS';

-- @exercise Aggiungi a studente la colonna email VARCHAR(60) con DEFAULT 'non indicata': le righe esistenti lo ricevono
-- @check SELECT matricola, email FROM studente ORDER BY matricola;
-- @expect ALTER TABLE studente ADD COLUMN email VARCHAR(60) DEFAULT 'non indicata';

-- @exercise Rendi 'Milano' la città predefinita degli studenti, poi inserisci lo studente 2002 Anna Neri senza città
-- @check SELECT matricola, nome, cognome, citta FROM studente WHERE matricola = 2002;
-- @expect ALTER TABLE studente ALTER COLUMN citta SET DEFAULT 'Milano';
-- @expect INSERT INTO studente (matricola, nome, cognome) VALUES (2002, 'Anna', 'Neri');
