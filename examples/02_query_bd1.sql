-- ═══════════════════════════════════════════════════════════════════
--  Basi di Dati 1 — esercizi di interrogazione sullo schema "università"
--  Prima esegui 01_universita.sql. Poi apri la pagina Learn (Alt+L):
--  scrivi la risposta nella casella, Check (Ctrl+Enter) la corregge e
--  spiega cosa manca o cosa è in più.
--  Le soluzioni sono le righe "-- @expect". "Copy exercises for students"
--  (menu del tasto destro nell'editor) le sostituisce con un'impronta.
-- ═══════════════════════════════════════════════════════════════════
-- @database universita
USE universita;

-- @exercise Nome e cognome degli studenti di Milano, in ordine di cognome e nome
-- @expect SELECT nome, cognome FROM studente WHERE citta = 'Milano' ORDER BY cognome, nome;

-- @exercise Città degli studenti, senza ripetizioni (NULL compare una volta sola)
-- @expect SELECT DISTINCT citta FROM studente;

-- @exercise Studente, corso e voto degli esami del 2024 con voto fra 27 e 30, per voto decrescente, poi studente e corso
-- @expect SELECT studente, corso, voto FROM esame
-- @expect WHERE voto BETWEEN 27 AND 30 AND data >= '2024-01-01' AND data < '2025-01-01'
-- @expect ORDER BY voto DESC, studente, corso;

-- @exercise Matricola e nome degli studenti senza città
-- @expect SELECT matricola, nome FROM studente WHERE citta IS NULL;
-- @hint citta = NULL non è mai vero: per i valori mancanti serve IS NULL.

-- @exercise Cognomi degli studenti che iniziano per R o finiscono per "no"
-- @expect SELECT cognome FROM studente WHERE cognome LIKE 'R%' OR cognome LIKE '%no';

-- @exercise Per ogni esame: cognome dello studente, titolo del corso e voto, con un join implicito (FROM a, b, c WHERE ...)
-- @expect SELECT s.cognome, c.titolo, e.voto FROM studente s, esame e, corso c
-- @expect WHERE s.matricola = e.studente AND e.corso = c.codice;

-- @exercise La stessa domanda con JOIN esplicito: cognome dello studente, titolo del corso e voto di ogni esame
-- @expect SELECT s.cognome, c.titolo, e.voto FROM esame e
-- @expect JOIN studente s ON s.matricola = e.studente JOIN corso c ON c.codice = e.corso;

-- @exercise Titolo di ogni corso e cognome del docente, anche per i corsi senza docente (outer join)
-- @expect SELECT c.titolo, d.cognome AS docente FROM corso c LEFT JOIN docente d ON d.matricola = c.docente;

-- @exercise Coppie di studenti della stessa città, ognuna una volta: nome del primo, nome del secondo e città
-- @expect SELECT a.nome, b.nome, a.citta
-- @expect FROM studente a JOIN studente b ON a.citta = b.citta AND a.matricola < b.matricola;
-- @hint Con a.matricola < b.matricola ogni coppia compare una volta sola e nessuno è in coppia con sé stesso.

-- @exercise Per ogni corso: codice, numero di esami, media (AVG) e voto massimo
-- @expect SELECT corso, COUNT(*) AS esami, AVG(voto) AS media, MAX(voto) AS massimo FROM esame GROUP BY corso;

-- @exercise Studenti con almeno 3 esami e media almeno 27: matricola, numero di esami e media arrotondata a 2 decimali
-- @expect SELECT studente, COUNT(*) AS esami, ROUND(AVG(voto), 2) AS media
-- @expect FROM esame GROUP BY studente HAVING COUNT(*) >= 3 AND AVG(voto) >= 27;

-- @exercise Media ponderata sui CFU di ogni studente con esami: matricola, cognome e media arrotondata a 2 decimali
-- @expect SELECT s.matricola, s.cognome, ROUND(SUM(e.voto * c.cfu) / SUM(c.cfu), 2) AS media_ponderata
-- @expect FROM studente s JOIN esame e ON e.studente = s.matricola JOIN corso c ON c.codice = e.corso
-- @expect GROUP BY s.matricola, s.cognome;
-- @hint Ogni voto pesa quanto i CFU del suo corso: SUM(voto * cfu) / SUM(cfu).

-- @exercise Tutti gli studenti, anche senza esami: matricola, cognome, numero di esami e CFU acquisiti (0 se nessuno)
-- @expect SELECT s.matricola, s.cognome, COUNT(e.corso) AS esami, COALESCE(SUM(c.cfu), 0) AS cfu
-- @expect FROM studente s LEFT JOIN esame e ON e.studente = s.matricola LEFT JOIN corso c ON c.codice = e.corso
-- @expect GROUP BY s.matricola, s.cognome;
-- @hint COUNT(*) conta anche la riga vuota del LEFT JOIN: COUNT(e.corso) no. SUM di soli NULL è NULL.

-- @exercise Nome e cognome degli studenti che hanno preso almeno un 30 (con IN)
-- @expect SELECT nome, cognome FROM studente WHERE matricola IN (SELECT studente FROM esame WHERE voto = 30);

-- @exercise Nome degli studenti che non hanno mai sostenuto esami (con NOT EXISTS)
-- @expect SELECT nome FROM studente s WHERE NOT EXISTS (SELECT * FROM esame e WHERE e.studente = s.matricola);
-- @hint Anche NOT IN (SELECT studente FROM esame) dà lo stesso risultato, perché esame.studente non è mai NULL.

-- @exercise Il voto più alto di BD1 e chi l'ha preso: studente e voto, con una subquery scalare
-- @expect SELECT studente, voto FROM esame
-- @expect WHERE corso = 'BD1' AND voto = (SELECT MAX(voto) FROM esame WHERE corso = 'BD1');

-- @exercise Esami con un voto superiore alla media del proprio corso: studente, corso e voto (subquery correlata)
-- @expect SELECT e.studente, e.corso, e.voto FROM esame e
-- @expect WHERE e.voto > (SELECT AVG(e2.voto) FROM esame e2 WHERE e2.corso = e.corso);

-- @exercise Studenti con la media più alta: matricola e media (AVG), con >= ALL
-- @expect SELECT studente, AVG(voto) AS media FROM esame GROUP BY studente
-- @expect HAVING AVG(voto) >= ALL (SELECT AVG(voto) FROM esame GROUP BY studente);

-- @exercise Divisione: nome e cognome degli studenti che hanno superato tutti i corsi del docente 101
-- @expect SELECT s.nome, s.cognome FROM studente s WHERE NOT EXISTS (
-- @expect SELECT * FROM corso c WHERE c.docente = 101
-- @expect AND NOT EXISTS (SELECT * FROM esame e WHERE e.studente = s.matricola AND e.corso = c.codice));
-- @hint Non esiste un corso del docente 101 per cui non esista un esame dello studente: due NOT EXISTS annidati.

-- @exercise La stessa divisione col conteggio: matricola di chi ha tanti esami del docente 101 quanti sono i suoi corsi
-- @expect SELECT e.studente FROM esame e JOIN corso c ON c.codice = e.corso WHERE c.docente = 101
-- @expect GROUP BY e.studente HAVING COUNT(*) = (SELECT COUNT(*) FROM corso WHERE docente = 101);

-- @exercise Città degli studenti più 'Pavia', senza ripetizioni e senza NULL (UNION)
-- @expect SELECT citta FROM studente WHERE citta IS NOT NULL UNION SELECT 'Pavia';
-- @hint UNION elimina i duplicati, UNION ALL no.

-- @exercise Matricola degli studenti che hanno superato sia BD1 sia BD2 (INTERSECT)
-- @expect SELECT studente FROM esame WHERE corso = 'BD1' INTERSECT SELECT studente FROM esame WHERE corso = 'BD2';

-- @exercise Matricola degli studenti che hanno superato BD1 ma non BD2 (EXCEPT)
-- @expect SELECT studente FROM esame WHERE corso = 'BD1' EXCEPT SELECT studente FROM esame WHERE corso = 'BD2';

-- @exercise Con CREATE OR REPLACE VIEW, la vista carriera(studente, esami, media): numero di esami e media (AVG) per studente
-- @expect CREATE OR REPLACE VIEW carriera AS
-- @expect SELECT studente, COUNT(*) AS esami, AVG(voto) AS media FROM esame GROUP BY studente;
-- @check SELECT * FROM carriera

-- @exercise Quanti studenti hanno la media sopra 27? Una sola colonna, con WITH al posto di una vista
-- @expect WITH medie AS (SELECT studente, AVG(voto) AS media FROM esame GROUP BY studente)
-- @expect SELECT COUNT(*) AS studenti_sopra_27 FROM medie WHERE media > 27;

-- @exercise Numero medio di esami per studente, fra chi ne ha almeno uno (AVG su una tabella derivata)
-- @expect SELECT AVG(n) AS esami_medi FROM (SELECT studente, COUNT(*) AS n FROM esame GROUP BY studente) AS t;

-- @exercise Per ogni corso: codice e quanti voti alti (>= 28), medi (24-27) e bassi (< 24), con CASE
-- @expect SELECT corso,
-- @expect SUM(CASE WHEN voto >= 28 THEN 1 ELSE 0 END) AS alti,
-- @expect SUM(CASE WHEN voto BETWEEN 24 AND 27 THEN 1 ELSE 0 END) AS medi,
-- @expect SUM(CASE WHEN voto < 24 THEN 1 ELSE 0 END) AS bassi
-- @expect FROM esame GROUP BY corso;

-- @exercise I 3 voti migliori: studente, corso e voto, dal più alto; a pari voto prima l'esame più vecchio (LIMIT)
-- @expect SELECT studente, corso, voto FROM esame ORDER BY voto DESC, data LIMIT 3;

-- @exercise Cognome del docente e titolo del corso, compresi i docenti senza corsi e i corsi senza docente (FULL OUTER JOIN)
-- @expect SELECT d.cognome, c.titolo FROM docente d FULL OUTER JOIN corso c ON c.docente = d.matricola;

-- @exercise Esami con voto 30: studente, codice, titolo e voto, unendo esame e corso con JOIN ... USING (codice)
-- @expect SELECT studente, codice, titolo, voto
-- @expect FROM (SELECT studente, corso AS codice, voto FROM esame) AS e JOIN corso USING (codice) WHERE voto = 30;
-- @hint Rinomina esame.corso in codice in una tabella derivata: con USING la colonna comune compare una volta sola.

-- @exercise Corsi da superare, anche indirettamente, prima di Basi di dati 2: codice, titolo e livello (WITH RECURSIVE)
-- @expect WITH RECURSIVE prima(codice, livello) AS (
-- @expect SELECT richiede, 1 FROM propedeutico WHERE corso = 'BD2'
-- @expect UNION
-- @expect SELECT p.richiede, pr.livello + 1 FROM propedeutico p JOIN prima pr ON p.corso = pr.codice)
-- @expect SELECT pr.codice, c.titolo, pr.livello FROM prima pr JOIN corso c ON c.codice = pr.codice;
-- @hint Il primo SELECT prende i corsi richiesti da BD2, il secondo aggiunge quelli richiesti dai corsi già trovati.

-- @exercise Per ogni esame: corso, studente, voto e posizione nel proprio corso (RANK); in ordine di corso, posizione e studente
-- @expect SELECT corso, studente, voto, RANK() OVER (PARTITION BY corso ORDER BY voto DESC) AS posizione
-- @expect FROM esame ORDER BY corso, posizione, studente;

-- @exercise Il migliore di ogni corso: corso, studente e voto; a pari voto vince l'esame più vecchio (ROW_NUMBER), in ordine di corso
-- @expect SELECT corso, studente, voto FROM (
-- @expect SELECT corso, studente, voto, ROW_NUMBER() OVER (PARTITION BY corso ORDER BY voto DESC, data) AS r FROM esame
-- @expect ) AS t WHERE r = 1 ORDER BY corso;

-- @exercise CFU accumulati esame dopo esame da 1001 e 1003: studente, data, corso e cfu_accumulati (SUM OVER), per studente e data
-- @expect SELECT e.studente, e.data, e.corso, SUM(c.cfu) OVER (PARTITION BY e.studente ORDER BY e.data) AS cfu_accumulati
-- @expect FROM esame e JOIN corso c ON c.codice = e.corso WHERE e.studente IN (1001, 1003) ORDER BY e.studente, e.data;

-- @exercise Esami di BD1: corso, studente, voto e scarto dalla media del corso a 2 decimali (AVG OVER, senza GROUP BY), dallo scarto più alto
-- @expect SELECT corso, studente, voto, ROUND(voto - AVG(voto) OVER (PARTITION BY corso), 2) AS scarto
-- @expect FROM esame WHERE corso = 'BD1' ORDER BY scarto DESC;

-- @exercise Esami di 1001: studente, data, corso, voto e media di quell'esame e dei due precedenti a 2 decimali, in ordine di data
-- @expect SELECT studente, data, corso, voto,
-- @expect ROUND(AVG(voto) OVER (PARTITION BY studente ORDER BY data ROWS BETWEEN 2 PRECEDING AND CURRENT ROW), 2) AS media_mobile
-- @expect FROM esame WHERE studente = 1001 ORDER BY data;
-- @hint ROWS BETWEEN 2 PRECEDING AND CURRENT ROW prende la riga corrente e le due prima; senza, la finestra parte dal primo esame.
