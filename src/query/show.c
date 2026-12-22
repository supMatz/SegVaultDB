// Testo DDL delle tabelle (SHOW CREATE, dump), SHOW e DESCRIBE
// Separato da executor.c (CR-M6); tipi e funzioni condivisi in exec_int.h
#include "exec_int.h"
#include "../tx/binlog.h"

// ═════════════════════════════════════════════════════════════════
//  Script DDL di una tabella e SHOW
// ═════════════════════════════════════════════════════════════════

static const char* fk_action_name(int a) {
    switch (a) {
        case FK_CASCADE: return "CASCADE";  case FK_SET_NULL: return "SET NULL";
        case FK_SET_DEFAULT: return "SET DEFAULT"; case FK_RESTRICT: return "RESTRICT";
        default: return "NO ACTION";
    }
}

typedef SvStrBuf TBuf;                                       // testo dei CREATE TABLE (buffer comune, CR-B2)
#define tb_add svsb_printf

// i nomi sempre tra backtick, come MySQL: prima `order INT` o `my col INT` rendevano il testo non rieseguibile
// (dump che non si ripristinavano, CREATE TABLE ... LIKE che falliva)
static void tb_qcols(TBuf* b, const TableSchema* ts, const uint8_t* cols, int n) {
    for (int k = 0; k < n; k++) tb_add(b, "%s`%s`", k ? ", " : "", ts->columns[cols[k]].name);
}
static void tb_cols(TBuf* b, const TableSchema* ts, const uint8_t* cols, int n) {   // elenco da mostrare (SHOW CONSTRAINTS)
    for (int k = 0; k < n; k++) tb_add(b, "%s%s", k ? ", " : "", ts->columns[cols[k]].name);
}

// 'testo' con apici e backslash raddoppiati (il lexer tratta \ come escape)
static void tb_quoted(TBuf* b, const char* s) {
    svsb_putc(b, '\'');
    for (; *s; s++) {
        if (*s == '\'' || *s == '\\') svsb_putc(b, *s);
        svsb_putc(b, *s);
    }
    svsb_putc(b, '\'');
}

static void tb_fk(TBuf* b, const TableSchema* ts, const Constraint* c) {
    tb_add(b, "CONSTRAINT `%s` FOREIGN KEY (", c->name);
    tb_qcols(b, ts, c->cols, c->ncols);
    tb_add(b, ") REFERENCES `%s` (", c->ref_table);
    for (int k = 0; k < c->ncols; k++) tb_add(b, "%s`%s`", k ? ", " : "", c->ref_cols[k]);
    tb_add(b, ")");
    if (c->on_delete != FK_NO_ACTION) tb_add(b, " ON DELETE %s", fk_action_name(c->on_delete));
    if (c->on_update != FK_NO_ACTION) tb_add(b, " ON UPDATE %s", fk_action_name(c->on_update));
}

// le righe KEY degli indici
static void tb_indexes(TBuf* b, const TableSchema* t, const char* ind) {
    for (int i = 0; i < t->num_indexes; i++) {
        const Index* ix = &t->indexes[i];
        tb_add(b, ",\n%s%sKEY `%s` (", ind, ix->fulltext == 2 ? "SPATIAL " : ix->fulltext ? "FULLTEXT " : ix->unique ? "UNIQUE " : "", ix->name);
        int nc = ix->ncols > 0 ? ix->ncols : 1;
        for (int k = 0; k < nc; k++) {
            const char* cn = ix->ncols > 0 ? ix->cols[k] : ix->col_name;
            int ci = catalog_get_col_index((TableSchema*)t, cn);
            if (ci >= 0 && (t->columns[ci].flags & COLF_HIDDEN)) tb_add(b, "%s(%s)", k ? ", " : "", t->columns[ci].comment);
            else tb_add(b, "%s`%s`", k ? ", " : "", cn);   // parte funzionale (P4.26): l'espressione, non la colonna nascosta
        }
        svsb_putc(b, ')');
        if (ix->invisible) tb_add(b, " /*!80000 INVISIBLE */");
    }
}

// CREATE TABLE con colonne e vincoli; with_fk = false: senza le chiavi esterne (un dump le
// aggiunge alla fine con executor_fk_statements, quando tutte le tabelle hanno i dati).
// my (P3.13, SHOW CREATE TABLE): il testo come lo scrive MySQL, perché lo leggono mysqldump, gli ORM (la riflessione
// di SQLAlchemy riconosce solo questo formato), Adminer e phpMyAdmin: due spazi, tipi in minuscolo, attributi
// nell'ordine di MySQL (COLLATE, NOT NULL, DEFAULT, ON UPDATE, AUTO_INCREMENT, COMMENT), PRIMARY KEY e UNIQUE KEY
// su righe proprie, ") ENGINE=InnoDB DEFAULT CHARSET=utf8mb4" e niente ";". Senza: il testo di SegVault (dump,
// CREATE TABLE ... LIKE, "Copy as SQL"), che conserva anche i nomi dei vincoli
static char* create_statement(Catalog* cat, const char* db, const char* table, bool with_fk, bool my) {
    TableSchema* t = catalog_get_table(cat, db, table);
    if (!t) return NULL;
    TBuf b = {0};
    char pkname[SV_MAX_NAME_LEN + 8];
    snprintf(pkname, sizeof(pkname), "pk_%.58s", t->name);
    const Constraint* inline_pk = NULL;
    for (int i = 0; i < t->num_constraints; i++)
        if (t->constraints[i].kind == CONS_PRIMARY && t->constraints[i].ncols == 1 && !strcasecmp(t->constraints[i].name, pkname))
            inline_pk = &t->constraints[i];
    bool has_pk_cons = false;
    for (int i = 0; i < t->num_constraints; i++) if (t->constraints[i].kind == CONS_PRIMARY) has_pk_cons = true;
    tb_add(&b, "CREATE TABLE `%s` (", t->name);
    const char* ind = my ? "  " : "    ";
    for (int i = 0; i < t->num_columns; i++) {
        const Column* c = &t->columns[i];
        if (c->flags & COLF_HIDDEN) continue;           // colonna di un indice funzionale: torna nella riga KEY
        char type[48];
        if ((c->type == SV_TYPE_VARCHAR || c->type == SV_TYPE_CHAR) && c->size > 0)
            snprintf(type, sizeof(type), "%s(%d)", datatype_name(c->type), c->size);
        else if (c->type == SV_TYPE_DECIMAL && c->size > 0 && c->decimal_prec > 0)    // DECIMAL(p, s)
            snprintf(type, sizeof(type), "DECIMAL(%d,%d)", c->size, c->decimal_prec - 1);
        else if (c->type == SV_TYPE_DECIMAL && c->size > 0)
            snprintf(type, sizeof(type), "DECIMAL(%d)", c->size);
        else
            sv_strlcpy(type, sizeof(type), datatype_name(c->type));
        // tipi numerici come sono stati dichiarati: TINYINT, INT UNSIGNED, DECIMAL(5,2) UNSIGNED (prima diventavano
        // INT / BIGINT e un dump o CREATE TABLE ... LIKE perdeva limiti e UNSIGNED)
        bool numeric = c->type == SV_TYPE_INT || c->type == SV_TYPE_BIGINT || c->type == SV_TYPE_FLOAT || c->type == SV_TYPE_DECIMAL;
        if (numeric && c->sqltype[0] && strncasecmp(c->sqltype, "serial", 6) && strlen(c->sqltype) < sizeof(type)) {
            size_t k = 0;
            for (; c->sqltype[k]; k++) type[k] = (char)toupper((unsigned char)c->sqltype[k]);
            type[k] = '\0';
        } else if (numeric && !strncasecmp(c->sqltype, "serial", 6)) snprintf(type, sizeof(type), "BIGINT UNSIGNED");
        else if (vec_column_dim(c)) {   // MO4: VECTOR(N) resta VECTOR(N) in SHOW CREATE e nel dump
            size_t k = 0;
            for (; c->sqltype[k] && k + 1 < sizeof(type); k++) type[k] = (char)toupper((unsigned char)c->sqltype[k]);
            type[k] = '\0';
        }
        if (my) {
            if (c->type == SV_TYPE_BOOL) snprintf(type, sizeof(type), "tinyint(1)");
            for (char* q = type; *q; q++) *q = (char)tolower((unsigned char)*q);
        }
        if (is_text_col(c) && (c->flags & (COLF_CI | COLF_BIN)))
        {
            char cb[48];
            snprintf(type + strlen(type), sizeof(type) - strlen(type), " COLLATE %.32s", col_collation(t, c, cb, sizeof(cb)));
        }
        bool pk_here = (inline_pk && inline_pk->cols[0] == i) || (!has_pk_cons && c->primary_key);
        if (my) {                                       // `c` tipo [GENERATED ...] [NOT NULL] [DEFAULT] ... [AUTO_INCREMENT]
            tb_add(&b, "%s\n%s`%s` %s", i ? "," : "", ind, c->name, type);
            if (c->flags & COLF_GENERATED) tb_add(&b, " GENERATED ALWAYS AS (%s) %s", c->comment, (c->flags & COLF_VIRTUAL) ? "VIRTUAL" : "STORED");
            if (!c->nullable || c->primary_key || pk_here) svsb_puts(&b, " NOT NULL");
        } else
            tb_add(&b, "%s\n    `%s` %s%s%s%s", i ? "," : "", c->name, type, pk_here ? " PRIMARY KEY" : "",
                   c->auto_increment ? " AUTO_INCREMENT" : "", (!c->nullable && !c->primary_key) ? " NOT NULL" : "");
        if (c->flags & COLF_GENERATED) { if (!my) tb_add(&b, " GENERATED ALWAYS AS (%s) %s", c->comment, (c->flags & COLF_VIRTUAL) ? "VIRTUAL" : "STORED"); }
        else if (c->default_val[0] || c->has_default) {
            bool num = c->type == SV_TYPE_INT || c->type == SV_TYPE_BIGINT || c->type == SV_TYPE_FLOAT ||
                       c->type == SV_TYPE_DECIMAL || c->type == SV_TYPE_BOOL || !strcasecmp(c->default_val, "NULL");
            if (num || default_is_now(c->default_val)) tb_add(&b, " DEFAULT %s", c->default_val);
            else { svsb_puts(&b, " DEFAULT "); tb_quoted(&b, c->default_val); }
        }
        if (c->flags & COLF_ON_UPDATE_NOW) svsb_puts(&b, " ON UPDATE CURRENT_TIMESTAMP");   // prima perso
        if (my && c->auto_increment) svsb_puts(&b, " AUTO_INCREMENT");
        if (!(c->flags & COLF_GENERATED) && c->comment[0] && c->comment[0] != '\x01') { svsb_puts(&b, " COMMENT "); tb_quoted(&b, c->comment); }
    }
    if (my) {                                           // la chiave primaria per prima, come MySQL
        const Constraint* pk = NULL;
        for (int i = 0; i < t->num_constraints && !pk; i++) if (t->constraints[i].kind == CONS_PRIMARY) pk = &t->constraints[i];
        if (pk) { tb_add(&b, ",\n  PRIMARY KEY ("); tb_qcols(&b, t, pk->cols, pk->ncols); svsb_putc(&b, ')'); }
        else
            for (int i = 0; i < t->num_columns; i++)
                if (t->columns[i].primary_key) { tb_add(&b, ",\n  PRIMARY KEY (`%s`)", t->columns[i].name); break; }
    }
    for (int i = 0; my && i < t->num_constraints; i++)
        if (t->constraints[i].kind == CONS_UNIQUE) {
            tb_add(&b, ",\n  UNIQUE KEY `%s` (", t->constraints[i].name);
            tb_qcols(&b, t, t->constraints[i].cols, t->constraints[i].ncols);
            svsb_putc(&b, ')');
        }
    if (my) tb_indexes(&b, t, ind);
    for (int i = 0; i < t->num_constraints; i++) {
        const Constraint* c = &t->constraints[i];
        if (my && (c->kind == CONS_PRIMARY || c->kind == CONS_UNIQUE)) continue;
        if (c == inline_pk || (c->kind == CONS_FOREIGN && !with_fk)) continue;
        tb_add(&b, ",\n%s", ind);
        switch (c->kind) {
            case CONS_PRIMARY: tb_add(&b, "CONSTRAINT `%s` PRIMARY KEY (", c->name); tb_qcols(&b, t, c->cols, c->ncols); tb_add(&b, ")"); break;
            case CONS_UNIQUE:  tb_add(&b, "CONSTRAINT `%s` UNIQUE (", c->name); tb_qcols(&b, t, c->cols, c->ncols); tb_add(&b, ")"); break;
            case CONS_CHECK:   tb_add(&b, "CONSTRAINT `%s` CHECK (%s)", c->name, c->check); break;
            case CONS_FOREIGN: tb_fk(&b, t, c); break;
        }
    }
    // indici (prima persi: un dump ripristinato o CREATE TABLE ... LIKE non li aveva); in MySQL prima dei vincoli
    if (!my) tb_indexes(&b, t, ind);
    svsb_puts(&b, "\n)");
    bool coll = t->collation[0] && sv_name_ok(t->collation) && !strpbrk(t->collation, " ;'");
    if (my) {
        // la collation sempre: senza, "DEFAULT CHARSET=utf8mb4" si rilegge come utf8mb4_general_ci (MySQL e SegVault),
        // e una tabella che confronta i testi distinguendo le maiuscole (utf8mb4_bin, il default di SegVault) non lo
        // farebbe più dopo un ripristino da mysqldump
        char cs[32];
        tab_charset(t, cs, sizeof(cs));
        if (!coll) snprintf(cs, sizeof(cs), "utf8mb4");
        tb_add(&b, " ENGINE=InnoDB DEFAULT CHARSET=%s COLLATE=%s", cs, coll ? t->collation : "utf8mb4_bin");
        if (t->comment[0]) { svsb_puts(&b, " COMMENT="); tb_quoted(&b, t->comment); }
        return svsb_take(&b);
    }
    if (coll) tb_add(&b, " COLLATE %s", t->collation);
    if (t->comment[0]) { svsb_puts(&b, " COMMENT "); tb_quoted(&b, t->comment); }
    svsb_putc(&b, ';');
    return svsb_take(&b);
}

char* executor_create_statement(Catalog* cat, const char* db, const char* table, bool with_fk) {
    return create_statement(cat, db, table, with_fk, false);
}

// ALTER TABLE ... ADD CONSTRAINT per le chiavi esterne della tabella ("" se non ne ha)
char* executor_fk_statements(Catalog* cat, const char* db, const char* table) {
    TableSchema* t = catalog_get_table(cat, db, table);
    if (!t) return NULL;
    TBuf b = {0};
    tb_add(&b, "%s", "");
    for (int i = 0; i < t->num_constraints; i++) {
        if (t->constraints[i].kind != CONS_FOREIGN) continue;
        tb_add(&b, "ALTER TABLE `%s` ADD ", t->name);
        tb_fk(&b, t, &t->constraints[i]);
        tb_add(&b, ";\n");
    }
    return svsb_take(&b);
}

// risultato con colonne di testo
QueryResult* text_result(int ncols, const char* const* names) {
    QueryResult* r = sv_calloc(1, sizeof(QueryResult));
    if (!r) return NULL;
    r->success = true;
    r->num_cols = ncols;
    r->col_names = sv_calloc((size_t)ncols, sizeof(char*));
    r->col_types = sv_calloc((size_t)ncols, sizeof(char*));
    if (!r->col_names || !r->col_types) { db_result_free(r); return NULL; }
    for (int i = 0; i < ncols; i++) { r->col_names[i] = sv_strdup(names[i]); r->col_types[i] = sv_strdup("VARCHAR"); }
    return r;
}

bool text_row(QueryResult* r, int* cap, const char* const* vals) {
    if (r->num_rows >= *cap) {
        int nc = *cap ? *cap * 2 : 16;
        Row* nr = sv_realloc(r->rows, sizeof(Row) * (size_t)nc);
        if (!nr) return false;
        r->rows = nr;
        *cap = nc;
    }
    if (!db_row_set(&r->rows[r->num_rows], r->num_cols, vals, NULL)) return false;
    r->num_rows++;
    return true;
}

static QueryResult* exec_show_extra(ExecCtx* ctx, ASTNode* n) {
    const char* kind = n->select_stmt.table_name;
    Database* db = catalog_current_db(ctx->catalog);
    int cap = 0;
    char a[600], b2[600], c3[600];
    if (!strcmp(kind, "STATUS")) {
        static const char* const NAMES[] = { "Variable", "Value" };
        QueryResult* r = text_result(2, NAMES);
        if (!r) return result_error_msg("Out of memory");
        BufferStats stv;
        bp_stats(ctx->bp, &stv);
        BufferStats* st = &stv;
        int mi = 0;
        for (MemIndex* ix = g_mem_indexes; ix; ix = ix->next) mi++;
        long long pages = (long long)(sv_lseek(ctx->bp->db_fd, 0, SEEK_END) / SV_PAGE_SIZE);
        struct { const char* k; char v[64]; } rows[16];
        int nr = 0;
        #define STAT(name, ...) do { rows[nr].k = name; snprintf(rows[nr].v, sizeof(rows[nr].v), __VA_ARGS__); nr++; } while (0)
        STAT("page_size", "%d bytes", SV_PAGE_SIZE);
        STAT("database_pages", "%lld", pages);
        STAT("buffer_pool_frames", "%d (%d in use)", ctx->bp->capacity, ctx->bp->num_used);
        STAT("buffer_pool_policy", "CLOCK (second chance)");
        STAT("buffer_requests", "%llu", (unsigned long long)st->requests);
        STAT("buffer_hits", "%llu", (unsigned long long)st->hits);
        STAT("buffer_misses", "%llu (pages read from disk)", (unsigned long long)st->misses);
        STAT("buffer_hit_ratio", "%.2f%%", st->requests ? 100.0 * (double)st->hits / (double)st->requests : 100.0);
        STAT("buffer_evictions", "%llu", (unsigned long long)st->evictions);
        STAT("pages_written", "%llu", (unsigned long long)st->dirty_writes);
        STAT("pages_allocated", "%llu", (unsigned long long)st->new_pages);
        STAT("wal_size", "%lld bytes", ctx->wal ? (long long)wal_bytes(ctx->wal) : 0LL);
        STAT("wal_records", "%llu", ctx->wal ? (unsigned long long)ctx->wal->sequence : 0ULL);
        STAT("checkpoints", "%llu", ctx->wal ? (unsigned long long)ctx->wal->checkpoints : 0ULL);
        STAT("in_memory_indexes", "%d", mi);
        if (ctx->tx_id) STAT("transaction", "%llu (open)", (unsigned long long)ctx->tx_id);
        else            STAT("transaction", "none (autocommit)");
        #undef STAT
        for (int i = 0; i < nr; i++) {
            const char* v[2] = { rows[i].k, rows[i].v };
            if (!text_row(r, &cap, v)) { db_result_free(r); return result_error_msg("Out of memory"); }
        }
        return r;
    }
    // P4.5: SHOW WARNINGS / ERRORS [LIMIT ...] e SHOW COUNT(*) WARNINGS / ERRORS, senza database corrente
    if (!strcmp(kind, "WARNINGS") || !strcmp(kind, "ERRORS")) {
        bool errors = !strcmp(kind, "ERRORS");
        int nw = 0;
        const ExecWarning* w = executor_warnings(&nw);
        if (n->select_stmt.calc_found) {
            char head[40], val[24];
            snprintf(head, sizeof head, "@@session.%s_count", errors ? "error" : "warning");
            snprintf(val, sizeof val, "%d", errors ? 0 : executor_warning_count());
            const char* names[1] = { head };
            QueryResult* r = text_result(1, names);
            const char* v[1] = { val };
            if (!r || !text_row(r, &cap, v)) { if (r) db_result_free(r); return result_error_msg("Out of memory"); }
            return r;
        }
        static const char* const NAMES[] = { "Level", "Code", "Message" };
        QueryResult* r = text_result(3, NAMES);
        if (!r) return result_error_msg("Out of memory");
        int skip = n->select_stmt.offset, lim = n->select_stmt.has_limit ? n->select_stmt.limit : INT32_MAX;
        for (int i = 0; i < nw && lim > 0; i++) {
            if (errors) break;                                    // (gli errori non sono ancora registrati: P4.5)
            if (skip > 0) { skip--; continue; }
            char code[24];
            snprintf(code, sizeof code, "%d", w[i].code);
            const char* v[3] = { "Warning", code, w[i].message };
            if (!text_row(r, &cap, v)) { db_result_free(r); return result_error_msg("Out of memory"); }
            lim--;
        }
        return r;
    }
    // P4.4 fase 3: il log binario. Come MySQL vogliono un permesso globale (qui: amministratore)
    if (!strcmp(kind, "BINARY LOGS") || !strcmp(kind, "MASTER STATUS") || !strcmp(kind, "BINLOG EVENTS")) {
        if (ctx->user && ctx->user[0] && ctx->priv_off <= 0 && !auth_is_admin(ctx->user))
            return result_error_msg("Access denied; you need (at least one of) the SUPER, REPLICATION CLIENT privilege(s) for this operation");
        if (!strcmp(kind, "MASTER STATUS")) {                 // col binlog spento nessuna riga, come MySQL
            static const char* const NAMES[] = { "File", "Position", "Binlog_Do_DB", "Binlog_Ignore_DB", "Executed_Gtid_Set" };
            QueryResult* r = text_result(5, NAMES);
            if (!r) return result_error_msg("Out of memory");
            int64_t pos = 0;
            if (bl_status(a, sizeof(a), &pos)) {
                snprintf(b2, sizeof(b2), "%lld", (long long)pos);
                const char* v[5] = { a, b2, "", "", "" };
                if (!text_row(r, &cap, v)) { db_result_free(r); return result_error_msg("Out of memory"); }
            }
            return r;
        }
        BlFile files[256];
        int nf = bl_list(files, 256);
        if (!strcmp(kind, "BINARY LOGS")) {                   // i file che ci sono (anche col binlog spento)
            static const char* const NAMES[] = { "Log_name", "File_size", "Encrypted" };
            QueryResult* r = text_result(3, NAMES);
            if (!r) return result_error_msg("Out of memory");
            for (int i = 0; i < nf; i++) {
                snprintf(b2, sizeof(b2), "%lld", (long long)files[i].size);
                const char* v[3] = { files[i].name, b2, "No" };
                if (!text_row(r, &cap, v)) { db_result_free(r); return result_error_msg("Out of memory"); }
            }
            return r;
        }
        // SHOW BINLOG EVENTS [IN 'file'] [FROM pos] [LIMIT [o,] n]: un solo file (senza IN il primo), come MySQL
        static const char* const NAMES[] = { "Log_name", "Pos", "Event_type", "Server_id", "End_log_pos", "Info" };
        QueryResult* r = text_result(6, NAMES);
        if (!r) return result_error_msg("Out of memory");
        // nessun file di log (binlog mai acceso): insieme vuoto, come MySQL con log_bin = OFF
        if (nf <= 0) return r;
        const char* fname = n->select_stmt.table_alias[0] ? n->select_stmt.table_alias : files[0].name;
        int64_t from = n->select_stmt.show_like[0] ? strtoll(n->select_stmt.show_like, NULL, 10) : 4;
        BlReader* rd = bl_reader_open(fname, from, false);
        if (!rd) { db_result_free(r); return result_error_msg("Error when executing command SHOW BINLOG EVENTS: Could not find target log"); }
        int skip = n->select_stmt.offset, lim = n->select_stmt.has_limit ? n->select_stmt.limit : INT32_MAX;
        const uint8_t* ev;
        uint32_t len;
        int rc = 0;
        while (lim > 0 && (rc = bl_reader_next(rd, &ev, &len, 0)) == 1) {
            if (len < 19) { rc = -1; break; }
            if (skip > 0) { skip--; continue; }
            uint32_t sid = (uint32_t)ev[5] | (uint32_t)ev[6] << 8 | (uint32_t)ev[7] << 16 | (uint32_t)ev[8] << 24;
            uint32_t sz  = (uint32_t)ev[9] | (uint32_t)ev[10] << 8 | (uint32_t)ev[11] << 16 | (uint32_t)ev[12] << 24;
            uint32_t end = (uint32_t)ev[13] | (uint32_t)ev[14] << 8 | (uint32_t)ev[15] << 16 | (uint32_t)ev[16] << 24;
            char pos[24], ids[24], ends[24];
            snprintf(pos, sizeof pos, "%lld", (long long)end - (long long)sz);
            snprintf(ids, sizeof ids, "%u", sid);
            snprintf(ends, sizeof ends, "%u", end);
            bl_event_info(ev, len, c3, sizeof(c3));
            const char* v[6] = { fname, pos, bl_event_name(ev[4]), ids, ends, c3 };
            if (!text_row(r, &cap, v)) { rc = -2; break; }
            lim--;
        }
        bl_reader_close(rd);
        if (rc == -1) { db_result_free(r); return result_error_msg("Error when executing command SHOW BINLOG EVENTS: Wrong offset or I/O error"); }
        if (rc == -2) { db_result_free(r); return result_error_msg("Out of memory"); }
        return r;
    }
    if (!db) return result_error_msg("No database selected");
    // (SHOW TRIGGERS: riscritto dal parser su information_schema.TRIGGERS, con le colonne di MySQL)
    // SHOW CREATE VIEW v, e SHOW CREATE TABLE v se v è una vista: MySQL risponde così, e mysqldump lo chiede per ogni
    // vista (prima "Table not found" e il dump si fermava, P3.13). Colonne di MySQL
    if (!strcmp(kind, "CREATE VIEW") || (!strcmp(kind, "CREATE") && !catalog_get_table(ctx->catalog, db->name, n->select_stmt.table_alias) &&
                                         catalog_get_view(ctx->catalog, db->name, n->select_stmt.table_alias))) {
        ViewSchema* vs = catalog_get_view(ctx->catalog, db->name, n->select_stmt.table_alias);
        if (!vs) { snprintf(a, sizeof(a), "View '%.64s' not found", n->select_stmt.table_alias); return result_error_msg(a); }
        if (!priv_any(ctx, db->name, vs->name)) { snprintf(a, sizeof(a), "Access denied for user '%.63s' to view '%.64s'", ctx->user, vs->name); return result_error_msg(a); }
        static const char* const NAMES[] = { "View", "Create View", "character_set_client", "collation_connection" };
        QueryResult* r = text_result(4, NAMES);
        size_t dl = strlen(vs->definition) + 100;
        char* ddl = sv_malloc(dl);
        if (ddl) snprintf(ddl, dl, "CREATE VIEW `%s` AS %s", vs->name, vs->definition);
        const char* v[4] = { vs->name, ddl ? ddl : "", "utf8mb4", "utf8mb4_general_ci" };
        if (!r || !text_row(r, &cap, v)) { free(ddl); db_result_free(r); return result_error_msg("Out of memory"); }
        free(ddl);
        return r;
    }
    TableSchema* ts = catalog_get_table(ctx->catalog, db->name, n->select_stmt.table_alias);
    if (!ts) { snprintf(a, sizeof(a), "Table '%.64s' not found", n->select_stmt.table_alias); return result_error_msg(a); }
    if (!priv_any(ctx, db->name, ts->name)) { snprintf(a, sizeof(a), "Access denied for user '%.63s' to table '%.64s'", ctx->user, ts->name); return result_error_msg(a); }
    if (!strcmp(kind, "CREATE")) {
        static const char* const NAMES[] = { "Table", "Create Table" };
        QueryResult* r = text_result(2, NAMES);
        char* ddl = create_statement(ctx->catalog, db->name, ts->name, true, true);   // (come MySQL: P3.13)
        const char* v[2] = { ts->name, ddl ? ddl : "" };
        if (!r || !text_row(r, &cap, v)) { free(ddl); db_result_free(r); return result_error_msg("Out of memory"); }
        free(ddl);
        return r;
    }
    if (!strcmp(kind, "CONSTRAINTS")) {
        static const char* const NAMES[] = { "Name", "Type", "Columns", "References", "On delete", "On update", "Check" };
        QueryResult* r = text_result(7, NAMES);
        if (!r) return result_error_msg("Out of memory");
        bool pk_cons = false;
        for (int i = 0; i < ts->num_constraints; i++) if (ts->constraints[i].kind == CONS_PRIMARY) pk_cons = true;
        for (int i = 0; !pk_cons && i < ts->num_columns; i++)
            if (ts->columns[i].primary_key) {                    // formato precedente: colonna PRIMARY KEY
                const char* v[7] = { "PRIMARY", "PRIMARY KEY", ts->columns[i].name, NULL, NULL, NULL, NULL };
                text_row(r, &cap, v);
                break;
            }
        for (int i = 0; i < ts->num_constraints; i++) {
            const Constraint* c = &ts->constraints[i];
            TBuf cb = {0};
            tb_cols(&cb, ts, c->cols, c->ncols);
            sv_strlcpy(a, sizeof(a), cb.p ? cb.p : "");
            free(cb.p);
            b2[0] = '\0';
            if (c->kind == CONS_FOREIGN) {
                size_t len = (size_t)snprintf(b2, sizeof(b2), "%.64s (", c->ref_table);
                for (int k = 0; k < c->ncols && len < sizeof(b2); k++) len += (size_t)snprintf(b2 + len, sizeof(b2) - len, "%s%.64s", k ? ", " : "", c->ref_cols[k]);
                if (len < sizeof(b2)) snprintf(b2 + len, sizeof(b2) - len, ")");
            }
            sv_strlcpy(c3, sizeof(c3), c->check);
            const char* type = c->kind == CONS_PRIMARY ? "PRIMARY KEY" : c->kind == CONS_UNIQUE ? "UNIQUE" :
                               c->kind == CONS_FOREIGN ? "FOREIGN KEY" : "CHECK";
            bool fk = c->kind == CONS_FOREIGN;
            const char* v[7] = { c->name, type, c->kind == CONS_CHECK ? NULL : a, fk ? b2 : NULL,
                                 fk ? fk_action_name(c->on_delete) : NULL, fk ? fk_action_name(c->on_update) : NULL,
                                 c->kind == CONS_CHECK ? c3 : NULL };
            if (!text_row(r, &cap, v)) { db_result_free(r); return result_error_msg("Out of memory"); }
        }
        return r;
    }
    // INDEXES: chiavi, indici dichiarati e chiavi esterne, con lo stato dell'indice in memoria
    static const char* const NAMES[] = { "Name", "Columns", "Kind", "Built", "Distinct keys" };
    QueryResult* r = text_result(5, NAMES);
    if (!r) return result_error_msg("Out of memory");
    struct { char name[SV_MAX_NAME_LEN]; int cols[SV_MAX_KEY_COLS]; int n; const char* kind; } ix[SV_MAX_CONSTRAINTS * 2 + SV_MAX_INDEXES + 1];
    int nix = 0;
    KeyDef keys[SV_MAX_CONSTRAINTS + 1];
    int nk = table_keys(ts, keys, SV_MAX_CONSTRAINTS + 1);
    for (int k = 0; k < nk; k++) {
        sv_strlcpy(ix[nix].name, sizeof(ix[nix].name), keys[k].name);
        memcpy(ix[nix].cols, keys[k].cols, sizeof(int) * (size_t)keys[k].n);
        ix[nix].n = keys[k].n;
        ix[nix].kind = keys[k].primary ? "PRIMARY KEY (hash)" : "UNIQUE (hash)";
        nix++;
    }
    for (int i = 0; i < ts->num_indexes; i++) {
        int ci = catalog_get_col_index(ts, ts->indexes[i].col_name);
        if (ci < 0) continue;
        sv_strlcpy(ix[nix].name, sizeof(ix[nix].name), ts->indexes[i].name);
        ix[nix].cols[0] = ci; ix[nix].n = 1; ix[nix].kind = ts->indexes[i].fulltext == 2 ? "SPATIAL (R-tree)" : "INDEX (hash)";
        nix++;
    }
    for (int i = 0; i < ts->num_constraints; i++) {
        const Constraint* c = &ts->constraints[i];
        if (c->kind != CONS_FOREIGN) continue;
        sv_strlcpy(ix[nix].name, sizeof(ix[nix].name), c->name);
        for (int k = 0; k < c->ncols; k++) ix[nix].cols[k] = c->cols[k];
        ix[nix].n = c->ncols; ix[nix].kind = "FOREIGN KEY checks (hash)";
        nix++;
    }
    for (int i = 0; i < ts->num_columns; i++)
        if (ts->columns[i].auto_increment) {
            snprintf(ix[nix].name, sizeof(ix[nix].name), "auto_increment");
            ix[nix].cols[0] = i; ix[nix].n = 1; ix[nix].kind = "AUTO_INCREMENT (hash)";
            nix++;
            break;
        }
    for (int i = 0; i < nix; i++) {
        size_t len = 0;
        a[0] = '\0';
        for (int k = 0; k < ix[i].n && len < sizeof(a); k++)
            len += (size_t)snprintf(a + len, sizeof(a) - len, "%s%s", k ? ", " : "", ts->columns[ix[i].cols[k]].name);
        // indice costruito? (nome come in mi_get_cols)
        char nm[SV_MAX_NAME_LEN * 2];
        size_t nl = 0;
        nm[0] = '\0';
        for (int k = 0; k < ix[i].n && nl < sizeof(nm); k++)
            nl += (size_t)snprintf(nm + nl, sizeof(nm) - nl, "%s%s", k ? "," : "", ts->columns[ix[i].cols[k]].name);
        MemIndex* mi = NULL;
        for (MemIndex* m = g_mem_indexes; m; m = m->next)
            if (!strcasecmp(m->db, db->name) && !strcasecmp(m->table, ts->name) && !strcasecmp(m->col, nm)) mi = m;
        snprintf(b2, sizeof(b2), "%d", mi ? (int)mi->map.n : 0);
        const char* v[5] = { ix[i].name, a, ix[i].kind, mi ? "yes" : "no (built on first use)", mi ? b2 : NULL };
        if (!text_row(r, &cap, v)) { db_result_free(r); return result_error_msg("Out of memory"); }
    }
    return r;
}

QueryResult* exec_show(ExecCtx* ctx, ASTNode* n) {
    bool full = !strcmp(n->select_stmt.table_name, "FULL TABLES");
    if (full || !strcmp(n->select_stmt.table_name, "TABLES")) {     // come MySQL: anche le viste
        Database* db = catalog_current_db(ctx->catalog);
        int sys = db ? 0 : catalog_sys_of_index(catalog_current_index(ctx->catalog));
        if (sys) {                                         // USE information_schema / mysql / performance_schema / sys (P4.5)
            char shead[40];
            snprintf(shead, sizeof(shead), "Tables_in_%s", catalog_sys_schema_name(sys));
            const char* NAMES[] = { shead, "Table_type" };
            QueryResult* r = text_result(full ? 2 : 1, NAMES);
            int cap = 0;
            for (int i = 0; r && sysschema_table_name(sys, i); i++) {
                const char* v[2] = { sysschema_table_name(sys, i), sys == 4 ? "BASE TABLE" : "SYSTEM VIEW" };
                if (n->select_stmt.has_show_like && !like_match_esc(v[0], n->select_stmt.show_like, '\\')) continue;
                if (!text_row(r, &cap, v)) { db_result_free(r); r = NULL; }
            }
            return r ? r : result_error_msg("Out of memory");
        }
        if (!db) return result_error_msg("No database selected");
        char head[SV_MAX_NAME_LEN + 12];                                           // come MySQL: Tables_in_<database>
        snprintf(head, sizeof(head), "Tables_in_%s", db->name);
        const char* NAMES[] = { head, "Table_type" };
        QueryResult* r = text_result(full ? 2 : 1, NAMES);
        int cap = 0;
        for (int i = 0; r && i < db->num_tables + db->num_views; i++) {
            bool view = i >= db->num_tables;
            const char* v[2] = { view ? db->views[i - db->num_tables].name : db->tables[i]->name, view ? "VIEW" : "BASE TABLE" };
            if (n->select_stmt.has_show_like && !like_match_esc(v[0], n->select_stmt.show_like, '\\')) continue;
            if (!priv_any(ctx, db->name, v[0])) continue;              // come MySQL: solo le tabelle con qualche permesso
            if (!text_row(r, &cap, v)) { db_result_free(r); r = NULL; }
        }
        return r ? r : result_error_msg("Out of memory");
    }
    if (strcmp(n->select_stmt.table_name, "TABLES") && strcmp(n->select_stmt.table_name, "DATABASES"))
        return exec_show_extra(ctx, n);
    bool tables = strcmp(n->select_stmt.table_name, "TABLES") == 0;
    Database* db = catalog_current_db(ctx->catalog);
    if (tables && !db) return result_error_msg("No database selected");
    QueryResult* r = sv_calloc(1, sizeof(QueryResult));
    r->success = true;

    if (!tables) {
        r->num_cols = 1;
        r->col_names = sv_calloc(1, sizeof(char*));
        r->col_names[0] = sv_strdup("Database");
        r->rows = sv_calloc((size_t)ctx->catalog->num_databases + 5, sizeof(Row));
        r->num_rows = 0;
        // come MySQL: gli schemi di sistema ci sono sempre (anche nel filtro con LIKE); un database vero con lo stesso nome vince
        static const char* const SYS[] = { "information_schema", "mysql", "performance_schema", "sys" };
        for (int i = 0; i < 4; i++) {
            const char* v = SYS[i];
            if (i && catalog_get_db(ctx->catalog, v)) continue;
            if (!n->select_stmt.has_show_like || like_match_esc(v, n->select_stmt.show_like, '\\'))
                db_row_set(&r->rows[r->num_rows++], 1, &v, NULL);
        }
        for (int i = 0; i < ctx->catalog->num_databases; i++) {
            const char* v = ctx->catalog->databases[i].name;
            if (n->select_stmt.has_show_like && !like_match_esc(v, n->select_stmt.show_like, '\\')) continue;
            db_row_set(&r->rows[r->num_rows++], 1, &v, NULL);
        }
    } else {
        r->num_cols = 1;
        r->col_names = sv_calloc(1, sizeof(char*));
        r->col_names[0] = sv_strdup("Tables");
        r->num_rows = db->num_tables;
        r->rows = sv_calloc(r->num_rows, sizeof(Row));
        for (int i = 0; i < r->num_rows; i++) {
            const char* v = db->tables[i]->name;
            db_row_set(&r->rows[i], 1, &v, NULL);
        }
    }
    return r;
}

QueryResult* exec_describe(ExecCtx* ctx, ASTNode* n) {
    Database* db = catalog_current_db(ctx->catalog);
    if (!db) return result_error_msg("No database selected");

    const char* tname = n->select_stmt.table_name;
    if (!tname[0]) return result_error_msg("No table specified");
    if (!priv_any(ctx, db->name, tname)) {
        char pm[300];
        snprintf(pm, sizeof(pm), "Access denied for user '%.63s' to table '%.64s'", ctx->user, tname);
        return result_error_msg(pm);
    }

    int num_cols;
    ColumnInfo* cols = db_list_columns(db->name, tname, &num_cols);
    if (!cols && catalog_get_view(ctx->catalog, db->name, tname)) {   // vista: le colonne del suo risultato
        char q[300];
        snprintf(q, sizeof(q), "SELECT * FROM `%s` LIMIT 0", tname);
        TokenList* tk = lexer_tokenize(q);
        ParseResult* pr = tk ? parser_parse(tk) : NULL;
        QueryResult* vr = pr && pr->success && pr->count == 1 ? run_select_ex(ctx, pr->statements[0], 0, false, false) : NULL;
        if (pr) parse_result_free(pr);
        if (tk) lexer_free(tk);
        if (!vr || !vr->success) return vr ? vr : result_error_msg("Out of memory");
        static const char* const NAMES[] = { "Field", "Type", "Null", "Key" };
        QueryResult* r = text_result(4, NAMES);
        int cap = 0;
        for (int i = 0; r && i < vr->num_cols; i++) {
            const char* v[4] = { vr->col_names[i], vr->col_types && vr->col_types[i] ? vr->col_types[i] : "", "YES", "" };
            if (!text_row(r, &cap, v)) { db_result_free(r); r = NULL; }
        }
        db_result_free(vr);
        return r ? r : result_error_msg("Out of memory");
    }
    if (!cols) return result_error_msg("Table not found");

    QueryResult* r = sv_calloc(1, sizeof(QueryResult));
    r->success = true;
    r->num_cols = 4;
    r->col_names = sv_calloc(4, sizeof(char*));
    r->col_names[0] = sv_strdup("Field");
    r->col_names[1] = sv_strdup("Type");
    r->col_names[2] = sv_strdup("Null");
    r->col_names[3] = sv_strdup("Key");
    r->num_rows = num_cols;
    r->rows = sv_calloc(num_cols, sizeof(Row));
    for (int i = 0; i < num_cols; i++) {
        const char* key = cols[i].primary_key ? "PRI" : "";
        TableSchema* dts = catalog_get_table(ctx->catalog, db->name, tname);
        int ci = dts ? catalog_get_col_index(dts, cols[i].name) : -1;
        for (int k = 0; !key[0] && dts && ci >= 0 && k < dts->num_constraints; k++) {
            const Constraint* c = &dts->constraints[k];
            if (c->kind == CONS_UNIQUE && c->ncols == 1 && c->cols[0] == ci) key = "UNI";
        }
        for (int k = 0; !key[0] && dts && ci >= 0 && k < dts->num_constraints; k++) {
            const Constraint* c = &dts->constraints[k];
            for (int j = 0; (c->kind == CONS_FOREIGN || c->kind == CONS_UNIQUE) && j < c->ncols; j++) if (c->cols[j] == ci) key = "MUL";
        }
        const char* vals[4] = { cols[i].name, cols[i].type, cols[i].nullable ? "YES" : "NO", key };
        db_row_set(&r->rows[i], 4, vals, NULL);
    }
    db_columns_free(cols, num_cols);
    return r;
}

