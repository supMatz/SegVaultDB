<?php
// P3.13: PHP PDO_MYSQL (prepare emulati e nativi) e mysqli contro il protocollo MySQL di SegVault.
// Uso: php php_pdo.php PORTA
$port = (int)($argv[1] ?? 3306);
$pw = getenv('SV_PASSWORD') ?: '';
$checks = 0; $failed = 0;
function check($ok, $what, $extra = '') { global $checks, $failed; $checks++; if (!$ok) { $failed++; echo "FAIL php: $what $extra\n"; } }

foreach ([true, false] as $emulate) {
    $tag = $emulate ? 'PDO emulated' : 'PDO native';
    $db = new PDO("mysql:host=127.0.0.1;port=$port;charset=utf8mb4", 'root', $pw,
                  [PDO::ATTR_ERRMODE => PDO::ERRMODE_EXCEPTION, PDO::ATTR_EMULATE_PREPARES => $emulate]);
    $db->exec('DROP DATABASE IF EXISTS compat_php');
    $db->exec('CREATE DATABASE compat_php');
    $db->exec('USE compat_php');
    $db->exec('CREATE TABLE t (id INT AUTO_INCREMENT PRIMARY KEY, name VARCHAR(50) UNIQUE, price DECIMAL(10,2), created DATETIME, data BLOB, n BIGINT)');
    $st = $db->prepare('INSERT INTO t (name, price, created, data, n) VALUES (?, ?, ?, ?, ?)');
    $blob = "\x00\x01\x02\xff\xfe\x00";
    $st->bindValue(1, 'caffè ☕');
    $st->bindValue(2, '12.50');
    $st->bindValue(3, '2026-12-04 10:20:30');
    $st->bindValue(4, $blob, PDO::PARAM_LOB);
    $st->bindValue(5, 9007199254740993, PDO::PARAM_INT);
    $st->execute();
    check($db->lastInsertId() === '1', "$tag: lastInsertId", var_export($db->lastInsertId(), true));
    $st->execute(['nullo', null, null, null, null]);
    $q = $db->prepare('SELECT name, price, created, data, n FROM t WHERE id = ?');
    $q->execute([1]);
    $r = $q->fetch(PDO::FETCH_ASSOC);
    check($r['name'] === 'caffè ☕', "$tag: Unicode", var_export($r['name'], true));
    check((string)$r['price'] === '12.50', "$tag: DECIMAL", var_export($r['price'], true));
    check((string)$r['created'] === '2026-12-04 10:20:30', "$tag: DATETIME", var_export($r['created'], true));
    check($r['data'] === $blob, "$tag: BLOB", bin2hex((string)$r['data']));
    check((string)$r['n'] === '9007199254740993', "$tag: BIGINT", var_export($r['n'], true));
    $q->execute([2]);
    $r = $q->fetch(PDO::FETCH_ASSOC);
    check($r['price'] === null && $r['data'] === null && $r['n'] === null, "$tag: NULLs", json_encode($r));
    try { $st->execute(['nullo', null, null, null, null]); check(false, "$tag: duplicate must fail"); }
    catch (PDOException $e) { check(($e->errorInfo[1] ?? 0) == 1062 && $e->getCode() === '23000', "$tag: duplicate key 1062 / 23000", json_encode($e->errorInfo)); }
    $db->beginTransaction();
    $db->prepare('INSERT INTO t (name) VALUES (?)')->execute(['annullata']);
    $db->rollBack();
    check((int)$db->query('SELECT COUNT(*) FROM t')->fetchColumn() === 2, "$tag: ROLLBACK");
    $db->beginTransaction();
    $db->prepare('INSERT INTO t (name) VALUES (?)')->execute(['confermata']);
    $db->commit();
    check((int)$db->query('SELECT COUNT(*) FROM t')->fetchColumn() === 3, "$tag: COMMIT");
    // (righe 1, 2 e 4: l'id 3 è stato consumato dalla riga annullata, come con l'AUTO_INCREMENT di InnoDB)
    $u = $db->prepare('UPDATE t SET n = ? WHERE id <= ?');
    $u->execute([7, 10]);
    check($u->rowCount() === 3, "$tag: rowCount", var_export($u->rowCount(), true));
    $db->exec('DROP DATABASE compat_php');
}

if (class_exists('mysqli')) {
    mysqli_report(MYSQLI_REPORT_ERROR | MYSQLI_REPORT_STRICT);
    $m = new mysqli('127.0.0.1', 'root', $pw, '', $port);
    $m->set_charset('utf8mb4');
    $m->query('CREATE DATABASE IF NOT EXISTS compat_mysqli');
    $m->select_db('compat_mysqli');
    $m->query('CREATE TABLE IF NOT EXISTS t (id INT AUTO_INCREMENT PRIMARY KEY, v VARCHAR(20), d DOUBLE)');
    $s = $m->prepare('INSERT INTO t (v, d) VALUES (?, ?)');
    $v = 'ciao'; $d = 2.5;
    $s->bind_param('sd', $v, $d);
    $s->execute();
    check($m->insert_id === 1, 'mysqli: insert_id', var_export($m->insert_id, true));
    $s = $m->prepare('SELECT v, d FROM t WHERE id = ?');
    $id = 1;
    $s->bind_param('i', $id);
    $s->execute();
    $res = $s->get_result()->fetch_assoc();
    check($res['v'] === 'ciao' && abs($res['d'] - 2.5) < 1e-9, 'mysqli: prepared SELECT (binary protocol)', json_encode($res));
    $m->query('DROP DATABASE compat_mysqli');
    $m->close();
}
echo $failed ? "php: $failed of $checks checks FAILED\n" : "OK php: $checks checks\n";
exit($failed ? 1 : 0);
