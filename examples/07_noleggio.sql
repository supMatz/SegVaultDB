-- ═══════════════════════════════════════════════════════════════════
--  Database di esempio "noleggio": un videonoleggio
--  (ispirato allo schema classico dei negozi di film, dati inventati)
--  Esegui tutto con F5: crea il database e lo popola.
--  Film con attori e generi, copie nei negozi, noleggi e pagamenti.
-- ═══════════════════════════════════════════════════════════════════

DROP DATABASE IF EXISTS noleggio;     -- lo script si può rieseguire da capo
CREATE DATABASE noleggio;
USE noleggio;

CREATE TABLE genere (
    id    INT PRIMARY KEY,
    nome  VARCHAR(30) NOT NULL UNIQUE
);

CREATE TABLE film (
    id             INT PRIMARY KEY,
    titolo         VARCHAR(80) NOT NULL,
    anno           INT CHECK (anno BETWEEN 1900 AND 2100),
    durata         INT CHECK (durata > 0),            -- minuti
    genere         INT REFERENCES genere,
    tariffa        DECIMAL(5,2) NOT NULL DEFAULT 2.99 -- euro per un noleggio
);

CREATE TABLE attore (
    id       INT PRIMARY KEY,
    nome     VARCHAR(30) NOT NULL,
    cognome  VARCHAR(30) NOT NULL
);

-- FILM_ATTORE: chi recita in quale film (molti a molti)
CREATE TABLE film_attore (
    film    INT NOT NULL REFERENCES film ON DELETE CASCADE,
    attore  INT NOT NULL REFERENCES attore ON DELETE CASCADE,
    PRIMARY KEY (film, attore)
);

CREATE TABLE negozio (
    id     INT PRIMARY KEY,
    citta  VARCHAR(30) NOT NULL
);

-- COPIA: un dvd fisico di un film, in un negozio
CREATE TABLE copia (
    id       INT PRIMARY KEY,
    film     INT NOT NULL REFERENCES film,
    negozio  INT NOT NULL REFERENCES negozio
);

CREATE TABLE cliente (
    id       INT PRIMARY KEY,
    nome     VARCHAR(30) NOT NULL,
    cognome  VARCHAR(30) NOT NULL,
    negozio  INT NOT NULL REFERENCES negozio,
    attivo   BOOLEAN NOT NULL DEFAULT TRUE
);

CREATE TABLE noleggio (
    id             INT PRIMARY KEY,
    copia          INT NOT NULL REFERENCES copia,
    cliente        INT NOT NULL REFERENCES cliente,
    preso          DATE NOT NULL,
    restituito     DATE,                               -- NULL: ancora fuori
    CHECK (restituito IS NULL OR restituito >= preso)
);

CREATE TABLE pagamento (
    id        INT PRIMARY KEY,
    noleggio  INT NOT NULL REFERENCES noleggio,
    importo   DECIMAL(5,2) NOT NULL CHECK (importo > 0),
    data      DATE NOT NULL
);

INSERT INTO genere VALUES
    (1, 'Commedia'), (2, 'Fantascienza'), (3, 'Giallo'), (4, 'Animazione');

INSERT INTO film VALUES
    (1, 'Il faro sulla collina', 1998, 104, 3, 2.99),
    (2, 'Rotta per Titano', 2011, 131, 2, 3.99),
    (3, 'Pranzo di famiglia', 2004, 92, 1, 1.99),
    (4, 'Il gatto astronauta', 2019, 85, 4, 2.99),
    (5, 'Ombre al porto', 1987, 118, 3, 1.99),
    (6, 'Due biglietti per Lisbona', 2015, 99, 1, 2.99),
    (7, 'La neve di agosto', 2022, 97, 2, 3.99);

INSERT INTO attore VALUES
    (1, 'Livia', 'Marchetti'), (2, 'Tommaso', 'Serra'), (3, 'Nadia', 'Bruni'),
    (4, 'Ettore', 'Valli'), (5, 'Irene', 'Costa');

INSERT INTO film_attore VALUES
    (1, 1), (1, 4), (2, 2), (2, 3), (3, 1), (3, 5),
    (5, 4), (5, 3), (6, 5), (6, 2);

INSERT INTO negozio VALUES (1, 'Milano'), (2, 'Roma');

INSERT INTO copia VALUES
    (1, 1, 1), (2, 1, 2), (3, 2, 1), (4, 2, 1), (5, 3, 2),
    (6, 4, 1), (7, 4, 2), (8, 5, 2), (9, 6, 1), (10, 7, 2);

INSERT INTO cliente VALUES
    (1, 'Anna', 'Piras', 1, TRUE),
    (2, 'Luca', 'Fabbri', 1, TRUE),
    (3, 'Chiara', 'Donati', 2, TRUE),
    (4, 'Davide', 'Pace', 2, FALSE);

INSERT INTO noleggio VALUES
    (1, 1, 1, '2026-11-02', '2026-11-04'),
    (2, 3, 2, '2026-11-03', '2026-11-08'),
    (3, 5, 3, '2026-11-10', '2026-11-11'),
    (4, 6, 1, '2026-11-15', '2026-11-17'),
    (5, 8, 3, '2026-12-01', NULL),
    (6, 4, 2, '2026-12-03', NULL),
    (7, 9, 1, '2026-12-05', '2026-12-06');

INSERT INTO pagamento VALUES
    (1, 1, 2.99, '2026-11-02'), (2, 2, 3.99, '2026-11-03'),
    (3, 2, 2.00, '2026-11-08'),                       -- multa per il ritardo
    (4, 3, 1.99, '2026-11-10'), (5, 4, 2.99, '2026-11-15'),
    (6, 5, 1.99, '2026-12-01'), (7, 6, 3.99, '2026-12-03'),
    (8, 7, 2.99, '2026-12-05');

-- I film di ogni attore
SELECT a.nome, a.cognome, f.titolo
FROM attore a
JOIN film_attore fa ON fa.attore = a.id
JOIN film f ON f.id = fa.film
ORDER BY a.cognome, f.titolo;

-- Le copie ancora fuori, con chi le ha
SELECT f.titolo, c.nome, c.cognome, n.preso
FROM noleggio n
JOIN copia k ON k.id = n.copia
JOIN film f ON f.id = k.film
JOIN cliente c ON c.id = n.cliente
WHERE n.restituito IS NULL;

-- Quanto ha incassato ogni negozio
SELECT s.citta, SUM(p.importo) AS incasso
FROM pagamento p
JOIN noleggio n ON n.id = p.noleggio
JOIN copia k ON k.id = n.copia
JOIN negozio s ON s.id = k.negozio
GROUP BY s.citta;

-- I film mai noleggiati
SELECT titolo FROM film f
WHERE NOT EXISTS (SELECT 1 FROM copia k JOIN noleggio n ON n.copia = k.id WHERE k.film = f.id);
