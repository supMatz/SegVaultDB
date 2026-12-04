<?php
// P4.11: l'estensione phpredis (Laravel, Redis Object Cache di WordPress) contro il Redis di SegVault.
// Uso: php php_redis.php PORTA
$port = (int)($argv[1] ?? 6379);
$checks = 0; $failed = 0;
function check($ok, $what) { global $checks, $failed; $checks++; if (!$ok) { $failed++; echo "FAIL phpredis: $what\n"; } }
$r = new Redis();
check($r->connect('127.0.0.1', $port, 2.0), 'connect');
check($r->ping() !== false, 'ping');
check($r->set('a', 'caffè') && $r->get('a') === 'caffè', 'set / get');
check($r->setex('s', 100, 'x') && $r->ttl('s') === 100, 'setex / ttl');
check($r->incr('n') === 1 && $r->incrBy('n', 5) === 6, 'incr');
$r->hMSet('h', ['x' => '1', 'y' => '2']);
check($r->hGetAll('h') === ['x' => '1', 'y' => '2'], 'hash');
$r->rPush('l', 'a', 'b');
check($r->lRange('l', 0, -1) === ['a', 'b'] && $r->lPop('l') === 'a', 'list');
$r->zAdd('z', 1, 'a', 2, 'b');
check($r->zRange('z', 0, -1) === ['a', 'b'], 'zset');
check($r->multi()->set('t', 'v')->incr('tn')->exec() === [true, 1], 'multi / exec');
check($r->mGet(['a', 'nope']) === ['caffè', false], 'mget');
check($r->del('a', 'n') === 2 && $r->exists('a') === 0, 'del / exists');
$r->select(2); check($r->get('h') === false, 'select'); $r->select(0);
check($r->flushDB(), 'flushdb');
echo $failed ? "phpredis: $failed of $checks checks FAILED\n" : "OK phpredis: $checks checks\n";
exit($failed ? 1 : 0);
