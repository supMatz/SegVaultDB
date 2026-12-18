<?php
// P3.13, per webapps.sh: crea il database di prova "shop", oppure (import FILE) carica un dump di Adminer /
// phpMyAdmin in un database nuovo e controlla che tabella, vista, procedura, funzione e trigger funzionino.
//   php webapps_seed.php PORTA PASSWORD [import FILE.sql]
mysqli_report(MYSQLI_REPORT_ERROR | MYSQLI_REPORT_STRICT);
[$port, $pw] = [(int)$argv[1], $argv[2]];
$db = new mysqli('127.0.0.1', 'root', $pw, '', $port);
$db->set_charset('utf8mb4');

// divide uno script SQL in istruzioni: stringhe, commenti e DELIMITER (come il client mysql)
function statements(string $sql): array {
    $out = []; $cur = ''; $delim = ';'; $n = strlen($sql);
    for ($i = 0; $i < $n; ) {
        if (($i === 0 || $sql[$i - 1] === "\n") && trim($cur) === '' && preg_match('/\GDELIMITER[ \t]+(\S+)[^\n]*\n?/Ai', $sql, $m, 0, $i)) {
            $delim = $m[1]; $i += strlen($m[0]); $cur = ''; continue;
        }
        $c = $sql[$i];
        if ($c === "'" || $c === '"' || $c === '`') {
            $j = $i + 1;
            while ($j < $n && $sql[$j] !== $c) { if ($sql[$j] === '\\' && $c !== '`') $j++; $j++; }
            $cur .= substr($sql, $i, $j - $i + 1); $i = $j + 1; continue;
        }
        if (substr($sql, $i, 2) === '--' || $c === '#') { $e = strpos($sql, "\n", $i); $i = $e === false ? $n : $e + 1; continue; }
        if (substr($sql, $i, 2) === '/*' && substr($sql, $i, 3) !== '/*!') { $e = strpos($sql, '*/', $i + 2); $i = $e === false ? $n : $e + 2; continue; }
        if (substr($sql, $i, strlen($delim)) === $delim) { if (trim($cur) !== '') $out[] = trim($cur); $cur = ''; $i += strlen($delim); continue; }
        $cur .= $c; $i++;
    }
    if (trim($cur) !== '') $out[] = trim($cur);
    return $out;
}

if (($argv[3] ?? '') !== 'import') {
    $db->query('DROP DATABASE IF EXISTS shop');
    $db->query('CREATE DATABASE shop');
    $db->select_db('shop');
    $db->query("CREATE TABLE items (id INT AUTO_INCREMENT PRIMARY KEY, name VARCHAR(60) NOT NULL COMMENT 'product name',
                price DECIMAL(10,2) NOT NULL DEFAULT 0, added DATETIME NULL, note TEXT, stock INT NOT NULL DEFAULT 0,
                KEY idx_name (name)) COMMENT='catalogue'");
    $db->query("INSERT INTO items (name, price, added, note) VALUES ('mouse', 12.50, '2026-12-01 10:00:00', 'caff\u{e8}'),
                ('keyboard', 30, NULL, NULL), ('monitor', 199.99, '2026-12-02 09:30:00', 'it''s big')");
    $db->query('CREATE VIEW v_items AS SELECT id, UPPER(name) AS uname, price * 2 AS double_price FROM items');
    $db->query('CREATE PROCEDURE add_item(IN p_name VARCHAR(60), IN p_price DECIMAL(10,2)) MODIFIES SQL DATA
                BEGIN INSERT INTO items (name, price) VALUES (p_name, p_price); END');
    $db->query('CREATE FUNCTION item_count() RETURNS INT READS SQL DATA BEGIN RETURN (SELECT COUNT(*) FROM items); END');
    $db->query('CREATE TRIGGER items_bi BEFORE INSERT ON items FOR EACH ROW SET NEW.stock = 10');
    exit(0);
}

$target = 'shop_' . substr(md5($argv[4]), 0, 6);
if (!is_file($argv[4]) || filesize($argv[4]) === 0) { echo "FAIL import: empty dump $argv[4]\n"; exit(1); }
$db->query("DROP DATABASE IF EXISTS $target");
$db->query("CREATE DATABASE $target");
$db->select_db($target);
$failed = 0;
foreach (statements(file_get_contents($argv[4])) as $st) {
    if (preg_match('/^(USE|CREATE DATABASE)\b/i', $st)) continue;   // il dump va nel database nuovo
    try { $r = $db->query($st); if ($r instanceof mysqli_result) $r->free(); while ($db->more_results() && $db->next_result()); }
    catch (mysqli_sql_exception $e) { $failed++; echo "FAIL import: " . $e->getMessage() . "\n  " . substr($st, 0, 200) . "\n"; }
}
$check = function ($sql, $want, $what) use ($db, &$failed) {
    try { $row = $db->query($sql)->fetch_row(); $got = $row ? $row[0] : 'no rows'; } catch (mysqli_sql_exception $e) { $got = 'error: ' . $e->getMessage(); }
    if ((string)$got !== (string)$want) { $failed++; echo "FAIL after import: $what = " . var_export($got, true) . ", expected $want\n"; }
};
$check('SELECT COUNT(*) FROM items', 3, 'rows');
$check("SELECT note FROM items WHERE name = 'monitor'", "it's big", 'quoted text');
$check('SELECT item_count()', 3, 'function');
$check("SELECT uname FROM v_items WHERE id = 1", 'MOUSE', 'view');
try { $db->query("CALL add_item('pen', 1.5)"); } catch (mysqli_sql_exception $e) { $failed++; echo "FAIL after import: CALL: " . $e->getMessage() . "\n"; }
$check("SELECT stock FROM items WHERE name = 'pen'", 10, 'procedure + trigger');
$check("SELECT AUTO_INCREMENT FROM information_schema.TABLES WHERE TABLE_SCHEMA = '$target' AND TABLE_NAME = 'items'", 5, 'AUTO_INCREMENT');
$db->query("DROP DATABASE $target");
exit($failed ? 1 : 0);
