#!/bin/sh
# P4 / C2: import di un dump in stile mysqldump da SIZE_MB con `segvault-server --import`, in streaming.
# Fallisce se le righe importate non sono tutte, se c'è un errore o se la memoria massima supera MAX_RSS_MB.
#   sh bench/import.sh SERVER SIZE_MB [MAX_RSS_MB]      (es. 100, o 2048 150 nella CI settimanale)
# BENCH_DIR: dove scrivere dump e dati (default ./build-bench); IMPORT_ARGS: opzioni in più per il server (es. --cache-size 16)
set -eu
SERVER=$1; SIZE_MB=$2; MAX_RSS_MB=${3:-0}
BENCH_DIR=${BENCH_DIR:-$(pwd)/build-bench}
D="$BENCH_DIR/import-$SIZE_MB"
rm -rf "$D"; mkdir -p "$D/data"
# righe da ~200 byte, 500 per INSERT come mysqldump --extended-insert
ROWS=$(python3 -I - "$D/dump.sql" "$SIZE_MB" <<'EOF'
import sys
path, mb = sys.argv[1], int(sys.argv[2])
target, n = mb * 1048576, 0
with open(path, 'w') as f:
    f.write("-- MySQL dump 10.13  Distrib 8.0.36, for Linux (x86_64)\n/*!40101 SET NAMES utf8mb4 */;\n"
            "CREATE DATABASE /*!32312 IF NOT EXISTS*/ `bench`;\nUSE `bench`;\n"
            "DROP TABLE IF EXISTS `orders`;\nCREATE TABLE `orders` (\n  `id` int NOT NULL AUTO_INCREMENT,\n"
            "  `customer` varchar(64) NOT NULL,\n  `email` varchar(96) NOT NULL,\n  `total` decimal(10,2) NOT NULL,\n"
            "  `note` text,\n  `created` datetime NOT NULL,\n  PRIMARY KEY (`id`),\n  KEY `customer` (`customer`)\n"
            ") ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;\nLOCK TABLES `orders` WRITE;\n")
    while f.tell() < target:
        vals = []
        for _ in range(500):
            n += 1
            vals.append("(%d,'customer %d','user%d@example.com',%d.%02d,'note for order %d: %s','2026-%02d-%02d 12:%02d:00')"
                        % (n, n % 9973, n, n % 1000, n % 100, n, "x" * 60, n % 12 + 1, n % 28 + 1, n % 60))
        f.write("INSERT INTO `orders` VALUES " + ",".join(vals) + ";\n")
    f.write("UNLOCK TABLES;\n")
print(n)
EOF
)
# memoria massima del processo figlio (ru_maxrss, KB su Linux): GNU time non c'è dappertutto
python3 -I -c 'import resource, subprocess, sys
r = subprocess.call(sys.argv[1:], stdout=sys.stderr)
print("maxrss_kb %d" % resource.getrusage(resource.RUSAGE_CHILDREN).ru_maxrss, file=sys.stderr); sys.exit(r)' \
    "$SERVER" --quiet ${IMPORT_ARGS:-} --import "$D/dump.sql" "$D/data" > "$D/import.log" 2>&1 || { cat "$D/import.log"; exit 1; }
cat "$D/import.log" | grep -v "^import: [0-9]"
RSS=$(sed -n 's/^maxrss_kb //p' "$D/import.log")
LINE=$(grep "^import done" "$D/import.log")
GOT=$(echo "$LINE" | sed -n 's/.* \([0-9]*\) rows.*/\1/p')
ERR=$(echo "$LINE" | sed -n 's/.* \([0-9]*\) errors.*/\1/p')
SECS=$(echo "$LINE" | sed -n 's/.* \([0-9.]*\) s$/\1/p')
echo "import ${SIZE_MB} MB: $GOT / $ROWS rows, $ERR errors, ${SECS} s ($(python3 -c "print(round($SIZE_MB/$SECS,1))") MB/s), max RSS $((RSS / 1024)) MB"
fail=0
[ "$GOT" = "$ROWS" ] || { echo "FAIL: $GOT rows imported, $ROWS expected"; fail=1; }
[ "$ERR" = 0 ] || { echo "FAIL: $ERR errors"; fail=1; }
[ "$MAX_RSS_MB" = 0 ] || [ $((RSS / 1024)) -le "$MAX_RSS_MB" ] || { echo "FAIL: max RSS $((RSS / 1024)) MB > $MAX_RSS_MB MB"; fail=1; }
rm -rf "$D"
exit $fail
