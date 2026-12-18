-- P4.13: dati di partenza per il job migrate della CI (MariaDB 10.11): una base in stile WordPress e una in stile
-- sakila con viste, routine, trigger, evento, colonne generate, ENUM / SET, chiavi esterne, binari ed emoji.
CREATE DATABASE wp CHARACTER SET utf8mb4 COLLATE utf8mb4_unicode_ci;
USE wp;
CREATE TABLE wp_options (option_id bigint unsigned NOT NULL AUTO_INCREMENT, option_name varchar(191) NOT NULL DEFAULT '',
  option_value longtext NOT NULL, autoload varchar(20) NOT NULL DEFAULT 'yes', PRIMARY KEY (option_id), UNIQUE KEY option_name (option_name))
  ENGINE=InnoDB;
CREATE TABLE wp_posts (ID bigint unsigned NOT NULL AUTO_INCREMENT, post_author bigint unsigned NOT NULL DEFAULT 0,
  post_date datetime NOT NULL DEFAULT '0000-00-00 00:00:00', post_content longtext NOT NULL, post_title text NOT NULL,
  post_status varchar(20) NOT NULL DEFAULT 'publish', post_type varchar(20) NOT NULL DEFAULT 'post',
  PRIMARY KEY (ID), KEY type_status_date (post_type, post_status, post_date, ID)) ENGINE=InnoDB;
INSERT INTO wp_options (option_name, option_value) VALUES ('siteurl', 'http://wp.test'), ('blogname', 'Café 😀'),
  ('widget', 'a:1:{s:5:"title";s:6:"O\'Hara";}');
INSERT INTO wp_posts (post_date, post_content, post_title) VALUES (NOW(), 'riga1\nriga2\t\\fine', 'Ciao'), (NOW(), '', 'Vuoto');
INSERT INTO wp_posts (post_content, post_title) SELECT CONCAT('post ', seq), CONCAT('t', seq) FROM seq_1_to_3000;

CREATE DATABASE sakila;
USE sakila;
CREATE TABLE category (id int PRIMARY KEY, name varchar(40) NOT NULL);
CREATE TABLE film (id int NOT NULL AUTO_INCREMENT PRIMARY KEY, title varchar(100) NOT NULL, category_id int,
  rating enum('G','PG','R') DEFAULT 'G', features set('Trailers','Commentaries') DEFAULT NULL, price decimal(6,2) NOT NULL DEFAULT 4.99,
  price_vat decimal(7,2) AS (price * 1.22) VIRTUAL, poster blob, flags bit(4) DEFAULT b'0101', updated timestamp NOT NULL DEFAULT CURRENT_TIMESTAMP ON UPDATE CURRENT_TIMESTAMP,
  FOREIGN KEY (category_id) REFERENCES category (id));
CREATE TABLE audit (msg varchar(200));
INSERT INTO category VALUES (1, 'Drama'), (2, 'Comedy');
INSERT INTO film (title, category_id, rating, features, poster) VALUES ('Uno', 1, 'PG', 'Trailers,Commentaries', 0x00FF27225C0A), ('Due', 2, 'R', NULL, NULL);
CREATE VIEW film_list AS SELECT f.title, c.name AS category FROM film f JOIN category c ON c.id = f.category_id;
DELIMITER $$
CREATE FUNCTION vat(p decimal(6,2)) RETURNS decimal(7,2) DETERMINISTIC RETURN p * 1.22$$
CREATE PROCEDURE films_in(IN cat int) BEGIN SELECT title FROM film WHERE category_id = cat; END$$
CREATE TRIGGER film_ai AFTER INSERT ON film FOR EACH ROW BEGIN INSERT INTO audit VALUES (CONCAT('new ', NEW.title)); END$$
DELIMITER ;
CREATE EVENT cleanup ON SCHEDULE EVERY 1 DAY DISABLE DO DELETE FROM audit;
