-- ═══════════════════════════════════════════════════════════════════
--  Database di esempio "negozio": un piccolo e-commerce
--  Esegui tutto con F5: crea il database e lo popola.
--  Clienti, prodotti per categoria, ordini con le loro righe.
-- ═══════════════════════════════════════════════════════════════════

DROP DATABASE IF EXISTS negozio;      -- lo script si può rieseguire da capo
CREATE DATABASE negozio;
USE negozio;

CREATE TABLE categoria (
    id    INT PRIMARY KEY,
    nome  VARCHAR(40) NOT NULL UNIQUE
);

CREATE TABLE prodotto (
    id          INT PRIMARY KEY,
    nome        VARCHAR(60) NOT NULL,
    categoria   INT NOT NULL REFERENCES categoria,
    prezzo      DECIMAL(8,2) NOT NULL CHECK (prezzo > 0),
    giacenza    INT NOT NULL DEFAULT 0 CHECK (giacenza >= 0)
);

CREATE TABLE cliente (
    id         INT PRIMARY KEY,
    nome       VARCHAR(30) NOT NULL,
    cognome    VARCHAR(30) NOT NULL,
    email      VARCHAR(80) NOT NULL UNIQUE,
    citta      VARCHAR(30)
);

CREATE TABLE ordine (
    id        INT PRIMARY KEY,
    cliente   INT NOT NULL REFERENCES cliente ON DELETE CASCADE,
    data      DATE NOT NULL,
    stato     VARCHAR(12) NOT NULL DEFAULT 'nuovo'
              CHECK (stato IN ('nuovo', 'spedito', 'consegnato', 'annullato'))
);

CREATE TABLE riga_ordine (
    ordine     INT NOT NULL REFERENCES ordine ON DELETE CASCADE,
    prodotto   INT NOT NULL REFERENCES prodotto,
    quantita   INT NOT NULL CHECK (quantita > 0),
    prezzo     DECIMAL(8,2) NOT NULL,          -- il prezzo del giorno dell'ordine
    PRIMARY KEY (ordine, prodotto)
);

CREATE INDEX idx_ordine_cliente ON ordine (cliente);

INSERT INTO categoria VALUES
    (1, 'Libri'), (2, 'Elettronica'), (3, 'Casa'), (4, 'Sport');

INSERT INTO prodotto VALUES
    (1, 'Manuale di basi di dati', 1, 39.90, 25),
    (2, 'Romanzo giallo tascabile', 1, 9.50, 80),
    (3, 'Cuffie senza fili', 2, 59.00, 14),
    (4, 'Caricatore USB-C', 2, 19.90, 40),
    (5, 'Tastiera meccanica', 2, 89.00, 6),
    (6, 'Moka da 3 tazze', 3, 24.00, 30),
    (7, 'Set di asciugamani', 3, 32.50, 12),
    (8, 'Pallone da calcio', 4, 21.00, 18),
    (9, 'Tappetino da yoga', 4, 27.90, 0);

INSERT INTO cliente VALUES
    (1, 'Giulia', 'Ferri', 'giulia.ferri@example.com', 'Bologna'),
    (2, 'Marco', 'Galli', 'marco.galli@example.com', 'Torino'),
    (3, 'Sara', 'Conti', 'sara.conti@example.com', 'Bologna'),
    (4, 'Paolo', 'Riva', 'paolo.riva@example.com', 'Napoli'),
    (5, 'Elena', 'Moro', 'elena.moro@example.com', NULL);

INSERT INTO ordine VALUES
    (1, 1, '2026-10-02', 'consegnato'),
    (2, 2, '2026-10-05', 'consegnato'),
    (3, 1, '2026-11-11', 'spedito'),
    (4, 3, '2026-11-20', 'nuovo'),
    (5, 4, '2026-11-21', 'annullato'),
    (6, 2, '2026-12-01', 'nuovo');

INSERT INTO riga_ordine VALUES
    (1, 1, 1, 39.90), (1, 4, 2, 19.90),
    (2, 3, 1, 59.00),
    (3, 6, 1, 24.00), (3, 2, 3, 9.50),
    (4, 5, 1, 89.00), (4, 4, 1, 19.90),
    (5, 8, 2, 21.00),
    (6, 7, 2, 32.50), (6, 1, 1, 39.90);

-- Il totale di ogni ordine, col nome del cliente
SELECT o.id, c.nome, c.cognome, o.stato, SUM(r.quantita * r.prezzo) AS totale
FROM ordine o
JOIN cliente c ON c.id = o.cliente
JOIN riga_ordine r ON r.ordine = o.id
GROUP BY o.id, c.nome, c.cognome, o.stato
ORDER BY o.id;

-- Quanto ha incassato ogni categoria (senza gli ordini annullati)
SELECT k.nome AS categoria, SUM(r.quantita * r.prezzo) AS incasso
FROM riga_ordine r
JOIN prodotto p ON p.id = r.prodotto
JOIN categoria k ON k.id = p.categoria
JOIN ordine o ON o.id = r.ordine
WHERE o.stato <> 'annullato'
GROUP BY k.nome
ORDER BY incasso DESC;

-- I clienti che non hanno mai ordinato
SELECT nome, cognome FROM cliente
WHERE id NOT IN (SELECT cliente FROM ordine);

-- I prodotti esauriti
SELECT nome FROM prodotto WHERE giacenza = 0;
