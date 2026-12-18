// P3.13: i driver JDBC (MySQL Connector/J, MariaDB Connector/J) contro il protocollo MySQL di SegVault: prepared
// statement lato client e lato server, tipi (DECIMAL, DATETIME, BLOB, BIGINT, TINYINT(1) come booleano), errori,
// transazioni, batch, cursore lato server (useCursorFetch), metadati (DatabaseMetaData, usati dagli strumenti).
// Uso: java -cp DRIVER.jar Jdbc.java PORTA mysql|mariadb
import java.math.BigDecimal;
import java.sql.*;
import java.util.Arrays;

public class Jdbc {
    static int checks = 0, failed = 0;
    static String tag;

    static void check(boolean ok, String what) {
        checks++;
        if (!ok) { failed++; System.out.println("FAIL " + tag + ": " + what); }
    }

    public static void main(String[] args) throws Exception {
        int port = Integer.parseInt(args[0]);
        boolean maria = args[1].equals("mariadb");
        tag = maria ? "MariaDB Connector/J" : "MySQL Connector/J";
        String base = maria ? "jdbc:mariadb://127.0.0.1:" + port + "/" : "jdbc:mysql://127.0.0.1:" + port + "/";
        // MariaDB Connector/J 4 rifiuta il certificato della CA locale di SegVault senza sslMode=trust (o disable)
        String opts = maria ? "?user=root&password=&sslMode=trust" : "?user=root&password=&useSSL=false&allowPublicKeyRetrieval=true";
        String db = maria ? "compat_jdbc_maria" : "compat_jdbc_mysql";
        try (Connection c = DriverManager.getConnection(base + opts)) {
            try (Statement s = c.createStatement()) {
                s.execute("DROP DATABASE IF EXISTS " + db);
                s.execute("CREATE DATABASE " + db);
            }
        }
        // prepared statement lato server e cursore lato server (useCursorFetch: COM_STMT_FETCH)
        String extra = maria ? "&useServerPrepStmts=true" : "&useServerPrepStmts=true&useCursorFetch=true";
        try (Connection c = DriverManager.getConnection(base + db + opts + extra)) {
            try (Statement s = c.createStatement()) {
                s.execute("CREATE TABLE t (id INT AUTO_INCREMENT PRIMARY KEY, name VARCHAR(50) UNIQUE, price DECIMAL(10,2), "
                        + "created DATETIME, data BLOB, flag TINYINT(1), n BIGINT)");
            }
            byte[] blob = { 0, 1, 2, (byte) 255, (byte) 254, 0 };
            try (PreparedStatement p = c.prepareStatement("INSERT INTO t (name, price, created, data, flag, n) VALUES (?, ?, ?, ?, ?, ?)",
                    Statement.RETURN_GENERATED_KEYS)) {
                p.setString(1, "caffè ☕");
                p.setBigDecimal(2, new BigDecimal("12.50"));
                p.setTimestamp(3, Timestamp.valueOf("2026-12-04 10:20:30"));
                p.setBytes(4, blob);
                p.setBoolean(5, true);
                p.setLong(6, 9007199254740993L);
                check(p.executeUpdate() == 1, "insert row count");
                try (ResultSet k = p.getGeneratedKeys()) { check(k.next() && k.getLong(1) == 1, "generated key"); }
                p.setString(1, "nullo");
                p.setNull(2, Types.DECIMAL);
                p.setNull(3, Types.TIMESTAMP);
                p.setNull(4, Types.BLOB);
                p.setNull(5, Types.TINYINT);
                p.setNull(6, Types.BIGINT);
                p.executeUpdate();
            }
            try (PreparedStatement q = c.prepareStatement("SELECT name, price, created, data, flag, n FROM t WHERE id = ?")) {
                q.setInt(1, 1);
                try (ResultSet r = q.executeQuery()) {
                    check(r.next(), "row found");
                    check("caffè ☕".equals(r.getString(1)), "Unicode text: " + r.getString(1));
                    check(new BigDecimal("12.50").equals(r.getBigDecimal(2)), "DECIMAL: " + r.getBigDecimal(2));
                    check(Timestamp.valueOf("2026-12-04 10:20:30").equals(r.getTimestamp(3)), "DATETIME: " + r.getTimestamp(3));
                    check(Arrays.equals(blob, r.getBytes(4)), "BLOB bytes");
                    check(r.getBoolean(5) && Boolean.TRUE.equals(r.getObject(5)), "TINYINT(1) as a boolean: " + r.getObject(5));
                    check(r.getLong(6) == 9007199254740993L, "BIGINT: " + r.getLong(6));
                }
                q.setInt(1, 2);
                try (ResultSet r = q.executeQuery()) {
                    check(r.next() && r.getBigDecimal(2) == null && r.getTimestamp(3) == null && r.getBytes(4) == null && r.getObject(6) == null, "NULLs");
                }
            }
            try (PreparedStatement p = c.prepareStatement("INSERT INTO t (name) VALUES (?)")) {
                p.setString(1, "nullo");
                p.executeUpdate();
                check(false, "duplicate key must fail");
            } catch (SQLException e) {
                check(e.getErrorCode() == 1062 && "23000".equals(e.getSQLState()), "duplicate key 1062 / 23000: " + e.getErrorCode() + " " + e.getSQLState());
            }
            // transazioni
            c.setAutoCommit(false);
            try (Statement s = c.createStatement()) { s.executeUpdate("INSERT INTO t (name) VALUES ('annullata')"); }
            c.rollback();
            try (Statement s = c.createStatement(); ResultSet r = s.executeQuery("SELECT COUNT(*) FROM t")) { check(r.next() && r.getInt(1) == 2, "ROLLBACK"); }
            try (Statement s = c.createStatement()) { s.executeUpdate("INSERT INTO t (name) VALUES ('confermata')"); }
            c.commit();
            c.setAutoCommit(true);
            // batch
            try (PreparedStatement p = c.prepareStatement("INSERT INTO t (name, n) VALUES (?, ?)")) {
                for (int i = 0; i < 100; i++) { p.setString(1, "r" + i); p.setLong(2, i); p.addBatch(); }
                int[] res = p.executeBatch();
                check(res.length == 100, "batch of 100");
            }
            // cursore: poche righe per volta
            try (PreparedStatement p = c.prepareStatement("SELECT n FROM t WHERE name LIKE ? ORDER BY n")) {
                p.setFetchSize(10);
                p.setString(1, "r%");
                long sum = 0;
                int rows = 0;
                try (ResultSet r = p.executeQuery()) { while (r.next()) { sum += r.getLong(1); rows++; } }
                check(rows == 100 && sum == 4950, "fetch in pieces: " + rows + " rows, sum " + sum);
            }
            // metadati (strumenti, ORM)
            DatabaseMetaData md = c.getMetaData();
            boolean found = false;
            try (ResultSet r = md.getTables(db, null, "t", new String[] { "TABLE" })) { while (r.next()) found |= "t".equalsIgnoreCase(r.getString("TABLE_NAME")); }
            check(found, "DatabaseMetaData.getTables");
            int cols = 0;
            try (ResultSet r = md.getColumns(db, null, "t", "%")) { while (r.next()) cols++; }
            check(cols == 7, "DatabaseMetaData.getColumns: " + cols);
            try (Statement s = c.createStatement()) { s.execute("DROP DATABASE " + db); }
        }
        System.out.println(failed > 0 ? tag + ": " + failed + " of " + checks + " checks FAILED" : "OK " + tag + ": " + checks + " checks");
        System.exit(failed > 0 ? 1 : 0);
    }
}
