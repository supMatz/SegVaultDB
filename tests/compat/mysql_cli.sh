#!/bin/sh
# P3.13: il client mysql e mysqldump contro SegVault: query, poi dump del database e import in un altro, stesso
# contenuto. Uso: sh mysql_cli.sh PORTA   (mysql / mariadb e mysqldump / mariadb-dump nel PATH)
set -eu
PORT=$1
M=$(command -v mysql || command -v mariadb)
D=$(command -v mysqldump || command -v mariadb-dump)
run() { "$M" -h 127.0.0.1 -P "$PORT" -u root ${SV_PASSWORD:+-p"$SV_PASSWORD"} --protocol=TCP "$@"; }
fail=0
check() { if [ "$1" != "$2" ]; then echo "FAIL mysql cli: $3: '$1' (want '$2')"; fail=1; fi; }
run -e "DROP DATABASE IF EXISTS compat_cli; CREATE DATABASE compat_cli"
run compat_cli -e "CREATE TABLE t (id INT PRIMARY KEY, name VARCHAR(40), price DECIMAL(8,2), d DATE);
  INSERT INTO t VALUES (1, 'caffè', 1.50, '2026-12-04'), (2, 'it''s', NULL, NULL), (3, 'tab	here', 3.00, '2000-01-01');
  CREATE TABLE c (id INT PRIMARY KEY, tid INT, FOREIGN KEY (tid) REFERENCES t(id));
  INSERT INTO c VALUES (10, 1), (11, 3);
  CREATE VIEW v AS SELECT name FROM t WHERE price IS NOT NULL;
  CREATE TABLE lg (x INT);
  CREATE TRIGGER tg AFTER INSERT ON c FOR EACH ROW INSERT INTO lg VALUES (NEW.id);"
check "$(run -N -B compat_cli -e 'SELECT COUNT(*) FROM t')" "3" "count"
check "$(run -N -B compat_cli -e 'SELECT name FROM t WHERE id = 1')" "caffè" "Unicode"
check "$(run -N -B compat_cli -e 'SELECT SUM(price) FROM t')" "4.50" "DECIMAL sum"
check "$(run -N -B -e 'SELECT VERSION() IS NOT NULL')" "1" "VERSION()"
# dump e import: lo stesso contenuto in un altro database
"$D" -h 127.0.0.1 -P "$PORT" -u root ${SV_PASSWORD:+-p"$SV_PASSWORD"} --protocol=TCP --skip-lock-tables --no-tablespaces compat_cli > compat_dump.sql
run -e "DROP DATABASE IF EXISTS compat_cli2; CREATE DATABASE compat_cli2"
run compat_cli2 < compat_dump.sql
for q in "SELECT COUNT(*) FROM t" "SELECT GROUP_CONCAT(name ORDER BY id SEPARATOR '|') FROM t" "SELECT SUM(price) FROM t" \
         "SELECT COUNT(*) FROM c" "SELECT COUNT(*) FROM v" "SELECT COUNT(*) FROM information_schema.TRIGGERS WHERE TRIGGER_SCHEMA = DATABASE()"; do
    check "$(run -N -B compat_cli2 -e "$q")" "$(run -N -B compat_cli -e "$q")" "dump + import: $q"
done
run -e "DROP DATABASE compat_cli; DROP DATABASE compat_cli2"
rm -f compat_dump.sql
[ $fail = 0 ] && echo "OK mysql cli + mysqldump"
exit $fail
