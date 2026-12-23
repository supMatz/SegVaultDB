ifeq ($(OS), Windows_NT)
    PLATFORM_SRC = src/platform/win32.c src/platform/fonts_embed.c
    LIBS         = -lgdi32 -luser32 -lkernel32 -lws2_32 -lshell32 -lcomdlg32 -lole32 -luuid -liphlpapi -ladvapi32 -loleaut32 -lmsimg32
    OUT          = segvault.exe
    MKDIR        = mkdir
    RM           = del /Q /F
    SEP          = \\
else
    PLATFORM_SRC = src/platform/xlib.c src/platform/fonts_embed.c
    XFT_CFLAGS  := $(shell pkg-config --cflags xft 2>/dev/null || echo -I/usr/include/freetype2)
    XFT_LIBS    := $(shell pkg-config --libs xft xrender fontconfig 2>/dev/null || echo -lXft -lXrender -lfontconfig)
    LIBS         = -lX11 $(XFT_LIBS) -lm -pthread -ldl
    OUT          = segvault
    MKDIR        = mkdir -p
    RM           = rm -f
    SEP          = /
endif

CC       = gcc
CFLAGS   = -std=c11 -D_GNU_SOURCE -D_FILE_OFFSET_BITS=64 -D_FORTIFY_SOURCE=2 -Wall -Wextra -Wno-unused-parameter \
           -Wshadow -Wformat=2 -Wno-format-nonliteral -Wstrict-prototypes -g -O2
# solo per gli eseguibili Linux (MinGW non li supporta tutti): canary sullo stack, PIE, RELRO completo,
# e una sezione per funzione così il linker scarta il codice mai usato (su MinGW gonfierebbe i .exe);
# niente tabelle di unwind (O1: -270 KB, il C qui non le usa: né eccezioni né pthread_cancel né backtrace)
HARDEN_CFLAGS  = -fstack-protector-strong -fPIE -ffunction-sections -fdata-sections -fno-asynchronous-unwind-tables -fno-unwind-tables
HARDEN_LDFLAGS = -pie -Wl,-z,relro,-z,now -Wl,--gc-sections
ifeq ($(shell uname -s 2>/dev/null), Darwin)
    HARDEN_LDFLAGS =                 # il linker di macOS non ha -z relro / now (PIE è già il default)
endif
DEPFLAGS = -MMD -MP   # file .d: un header modificato ricompila chi lo include
BASE_INCLUDES = -Iinclude -Isrc -Isrc/app -Isrc/platform -Isrc/widgets -Isrc/catalog -Isrc/storage -Isrc/table -Isrc/index -Isrc/query -Isrc/tx -Isrc/bridge
INCLUDES = $(XFT_CFLAGS) -Iinclude -Isrc -Isrc/app -Isrc/platform -Isrc/widgets -Isrc/catalog -Isrc/storage -Isrc/table -Isrc/index -Isrc/query -Isrc/tx -Isrc/bridge

# ── Widget / GUI source files ──
WIDGET_SRCS = \
	src/widgets/widget.c \
	src/widgets/theme.c \
	src/widgets/settings.c \
	src/widgets/dock.c \
	src/app/result_export.c \
	src/app/export_bin.c \
	src/widgets/chart_view.c \
	src/app/csv_import.c \
	src/app/sql_text.c \
	src/app/sql_explain.c \
	src/app/sample_db.c \
	src/widgets/button.c \
	src/widgets/label.c \
	src/widgets/textbox.c \
	src/widgets/line_edit.c \
	src/widgets/table_view.c \
	src/widgets/tree_view.c \
	src/widgets/scrollbar.c \
	src/widgets/panel.c \
	src/widgets/splitter.c \
	src/widgets/server_view.c \
	src/widgets/folder_pick.c \
	src/app/grid_edit.c \
	src/app/table_design.c \
	src/widgets/table_designer.c \
	src/app/schema_model.c \
	src/widgets/schema_view.c \
	src/widgets/er_route.c \
	src/widgets/learn_view.c \
	src/app/db_tools.c \
	src/app/sites.c \
	src/app/devtools.c \
	src/app/migrate.c \
	src/app/migrate_db.c \
	src/app/remote_db.c \
	src/app/assistant.c \
	src/app/i18n.c \
	src/widgets/users_view.c \
	src/widgets/ui_script.c \
	src/widgets/sites_view.c \
	src/app/mysql_import.c \
	src/app/sql_import.c \
	src/app/gunzip.c \
	src/app/sql_dump.c \
	src/widgets/window.c \
	src/widgets/window_grid.c \
	src/widgets/window_exec.c \
	src/widgets/window_wait.c \
	src/widgets/window_files.c \
	src/widgets/window_panels.c \
	src/widgets/window_find.c \
	src/widgets/window_chat.c \
	src/widgets/window_dock.c \
	src/widgets/chat_md.c \
	src/widgets/window_draw.c \
	src/widgets/window_learn.c \
	src/widgets/window_history.c

# ── server HTTP/JSON (usato anche dalla GUI, modalità "API server") ──
NET_SRCS = src/server/server.c src/server/mysql_server.c src/server/mysql_client.c src/server/api.c src/server/sql_json.c src/server/web.c src/server/admin.c src/server/manifest.c src/server/login.c src/server/json.c src/server/mysql_wire.c src/server/fastcgi.c src/server/proxy.c src/server/mail.c src/server/live.c src/server/procs.c src/server/port_owner.c src/server/resp.c src/server/rewrite.c src/server/cgi.c src/server/tls.c src/server/h2.c src/app/png_write.c

# ── DB engine source files ──
ENGINE_SRCS = \
	src/catalog/schema.c \
	src/storage/page.c \
	src/storage/page_migrate.c \
	src/storage/buffer_pool.c \
	src/storage/engine_state.c \
	src/table/tuple.c \
	src/table/heap.c \
	src/table/overflow.c \
	src/index/bptree.c \
	src/query/lexer.c \
	src/query/parser.c \
	src/query/parse_expr.c \
	src/query/parse_routine.c \
	src/query/parse_load.c \
	src/query/parse_tablefunc.c \
	src/query/parse_compat.c \
	src/query/parse_ddl.c \
	src/query/executor.c \
	src/query/alter.c \
	src/query/funcindex.c \
	src/query/dml.c \
	src/query/eval.c \
	src/query/eval_date.c \
	src/query/eval_mysql.c \
	src/query/eval_geo.c \
	src/query/eval_vec.c \
	src/query/routine.c \
	src/query/show.c \
	src/query/memindex.c \
	src/query/spatial_index.c \
	src/query/fulltext_index.c \
	src/query/infoschema.c \
	src/query/select.c \
	src/query/select_plan.c \
	src/query/select_window.c \
	src/query/select_sort.c \
	src/query/select_stream.c \
	src/query/explain.c \
	src/query/select_lateral.c \
	src/query/sqljson.c \
	src/query/regex.c \
	src/query/stats.c \
	src/query/decimal.c \
	src/tx/wal.c \
	src/tx/binlog.c \
	src/tx/binlog_apply.c \
	src/tx/transaction.c \
	src/bridge/db_api.c \
	src/bridge/db_maint.c \
	src/bridge/db_mvcc.c \
	src/bridge/db_session_rw.c \
	src/bridge/db_locks.c \
	src/bridge/db_backup.c \
	src/bridge/db_admin.c \
	src/bridge/locks.c \
	src/bridge/auth.c \
	src/platform/win_acl.c

# ── Targets ──
#   full   — app desktop (editor SQL e server API) con il motore
#   all    — full + segvault-server (default)

FULL_SRCS = src/main.c $(PLATFORM_SRC) $(WIDGET_SRCS) $(NET_SRCS) $(ENGINE_SRCS)
FULL_OBJS = $(FULL_SRCS:.c=.o)

.PHONY: all full clean check-sizes coverage coverage-baseline test test-asan test-tsan test-offline test-close test-chat test-a11y test-win test-uia fuzz windows bench bench-readme bench-baseline bench-check bench-ci server lib so test-embed test-vscode dist packages

all: full server

# ── server HTTP/JSON (nessuna GUI, nessuna libreria X11): segvault-server ──
SERVER_SRCS = src/server/main.c src/server/service.c src/server/replica.c $(NET_SRCS) src/app/sql_text.c src/app/mysql_import.c src/app/sql_import.c src/app/gunzip.c src/app/sql_dump.c src/app/grid_edit.c $(ENGINE_SRCS)
SERVER_OBJS = $(patsubst %.c,build-server/%.o,$(SERVER_SRCS))

server: segvault-server

segvault-server: $(SERVER_OBJS)
	$(CC) $(CFLAGS) $(HARDEN_LDFLAGS) -o $@ $(SERVER_OBJS) -lm -pthread -ldl
	@echo "=== Server build: segvault-server ==="

build-server/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(HARDEN_CFLAGS) $(DEPFLAGS) $(BASE_INCLUDES) -c $< -o $@

# ── libreria statica del motore, per incorporarlo in un'app C/C++ (come SQLite): libsegvault.a ──
LIB_OBJS = $(patsubst %.c,build-server/%.o,$(ENGINE_SRCS))

lib: libsegvault.a

libsegvault.a: $(LIB_OBJS)
	ar rcs $@ $(LIB_OBJS)
	@echo "=== Library: libsegvault.a (header: src/bridge/db_api.h) ==="

# ── libreria condivisa per i binding in-process (EC1): Python, Node, .NET (header: src/bridge/embed.h) ──
SO_SRCS = $(ENGINE_SRCS) src/server/json.c src/server/sql_json.c src/app/sql_text.c src/bridge/embed.c
SO_OBJS = $(patsubst %.c,build-so/%.o,$(SO_SRCS))

so: libsegvault.so

libsegvault.so: $(SO_OBJS)
	$(CC) $(CFLAGS) -shared -Wl,-z,relro,-z,now -Wl,--gc-sections -o $@ $(SO_OBJS) -lm -pthread
	@echo "=== Library: libsegvault.so (header: src/bridge/embed.h) ==="

build-so/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -fPIC -fvisibility=hidden -fstack-protector-strong -ffunction-sections -fdata-sections $(DEPFLAGS) $(BASE_INCLUDES) -c $< -o $@

# binding Python (ctypes) e Node (N-API, se c'è node_api.h) contro la .so appena costruita
NODE_INC ?= $(firstword $(wildcard /usr/include/node /usr/local/include/node))
bindings/node/segvault.node: bindings/node/addon.c src/bridge/embed.h libsegvault.so
	$(CC) $(CFLAGS) -shared -fPIC -I$(NODE_INC) -Isrc/bridge -o $@ bindings/node/addon.c -L. -lsegvault -Wl,-rpath,'$$ORIGIN/../..'

test-embed: libsegvault.so
	(ulimit -v 4000000; SEGVAULT_LIB=$(CURDIR)/libsegvault.so timeout 300 python3 -I bindings/python/test_segvault_local.py)
	@if [ -n "$(NODE_INC)" ] && command -v node >/dev/null; then $(MAKE) bindings/node/segvault.node && \
		(ulimit -v 8000000; timeout 300 node bindings/node/test.js); else echo "(Node/node_api.h assenti: prova Node saltata)"; fi

# estensione VS Code (editors/vscode): lib.js e comandi contro un segvault-server vero, vscode finto
test-vscode: segvault-server
	(ulimit -v 8000000; timeout 300 node editors/vscode/test.js $(CURDIR)/segvault-server)

full: $(FULL_OBJS)
	$(CC) $(CFLAGS) $(HARDEN_LDFLAGS) -o $(OUT) $(FULL_OBJS) $(LIBS)
	@echo "=== Full build: $(OUT) ==="

BTREE_TEST_SRCS = tests/test_btree.c src/index/bptree.c src/storage/buffer_pool.c src/storage/page.c \
                  src/table/tuple.c src/catalog/schema.c src/storage/engine_state.c

SQL_TEST_SRCS = tests/test_sql.c $(ENGINE_SRCS)

EXAMPLES_TEST_SRCS = tests/test_examples.c src/app/sql_text.c src/app/db_tools.c src/app/i18n.c src/app/sql_dump.c \
	src/app/sql_import.c src/app/mysql_import.c src/app/gunzip.c src/app/grid_edit.c $(ENGINE_SRCS)

test: test_engine test_btree test_sites test_devtools test_migrate test_i18n test_sql test_mysql test_examples test_server test_web test_mail test_redis test_tls test_php test_textbox test_grid_edit test_table_design test_schema_model test_schema_view test_learn_view test_sites_view test_chat_md test_dock test_sql_text test_line_edit test_service test_settings test_db_tools test_png test_auth test_sessions test_parallel test_mysql_import test_overflow test_backup test_binlog_rows test_export test_durability test_h2 test_decimal test_platform test_strbuf segvault-server
	./test_btree
	./test_engine
	./test_sql
	./test_mysql
	./test_examples
	./test_server
	./test_web
	./test_mail
	./test_redis
	./test_tls
	./test_php
	./test_textbox
	./test_grid_edit
	./test_table_design
	./test_schema_model
	./test_schema_view
	./test_learn_view
	./test_sites_view
	./test_chat_md
	./test_dock
	./test_sql_text
	./test_line_edit
	./test_service
	./test_settings
	./test_db_tools
	./test_png
	./test_auth
	./test_sites
	./test_devtools
	./test_migrate
	./test_i18n
	python3 tests/i18n_lint.py
	./test_sessions
	./test_parallel
	./test_mysql_import
	./test_overflow
	./test_backup
	./test_binlog_rows
	./test_export
	./test_durability
	./test_h2
	./test_decimal build-test-decimal.txt 10000 && python3 tests/check_decimal.py build-test-decimal.txt
	./test_platform
	./test_strbuf
	out=$$(timeout 10 ./segvault-server -d /tmp/x 2>&1); test $$? = 2 && echo "$$out" | grep -q 'did you mean the data directory'
	tests/container_env.sh ./segvault-server
	tests/verify_backup.sh ./segvault-server
	tests/replica.sh ./segvault-server
	tests/server_args.sh ./segvault-server

# piattaforma X11 (metodo di input, scala): senza display si salta da solo
# l'editor SQL senza finestra (piattaforma finta nel test): dump grandi, limite di 16 MB, annulla, tempo di disegno
TEST_TEXTBOX_SRCS = tests/test_textbox.c src/widgets/textbox.c src/app/sql_text.c src/widgets/widget.c src/widgets/theme.c src/platform/fonts_embed.c
test_textbox: $(TEST_TEXTBOX_SRCS) src/widgets/textbox.h
	$(CC) $(CFLAGS) -I. $(BASE_INCLUDES) -o test_textbox $(TEST_TEXTBOX_SRCS) -lm

test_strbuf: tests/test_strbuf.c include/sv_strbuf.h
	$(CC) $(CFLAGS) -o test_strbuf tests/test_strbuf.c

test_platform: tests/test_platform.c src/platform/xlib.c src/platform/a11y_atspi.c src/platform/a11y_frame.c src/platform/fonts_embed.c src/platform/platform.h
	$(CC) $(CFLAGS) $(INCLUDES) -o test_platform tests/test_platform.c src/platform/fonts_embed.c $(LIBS)

TEST_DESIGN_SRCS = tests/test_table_design.c src/app/table_design.c $(ENGINE_SRCS)

# designer di tabelle: CREATE / ALTER generati ed eseguiti sul motore
test_table_design: $(TEST_DESIGN_SRCS) src/app/table_design.h libsegvault.a
	$(CC) $(CFLAGS) -I. $(BASE_INCLUDES) -o test_table_design $(filter-out $(ENGINE_SRCS),$(TEST_DESIGN_SRCS)) libsegvault.a -lm -pthread

TEST_SCHEMA_SRCS = tests/test_schema_model.c src/app/schema_model.c $(ENGINE_SRCS)

# diagramma dello schema: relazioni, posizioni, layout e SQL delle azioni
test_schema_model: $(TEST_SCHEMA_SRCS) src/app/schema_model.h libsegvault.a
	$(CC) $(CFLAGS) -I. $(BASE_INCLUDES) -o test_schema_model $(filter-out $(ENGINE_SRCS),$(TEST_SCHEMA_SRCS)) libsegvault.a -lm -pthread

TEST_SVIEW_SRCS = tests/test_schema_view.c src/app/i18n.c src/widgets/theme.c src/platform/fonts_embed.c src/widgets/line_edit.c src/widgets/widget.c src/app/schema_model.c src/app/png_write.c src/widgets/er_route.c

# Designer ER: linee ortogonali e continue spostando le tabelle, costo di un frame con 300 tabelle
test_schema_view: $(TEST_SVIEW_SRCS) src/widgets/schema_view.c src/widgets/schema_view.h src/widgets/er_route.h tests/er_route_checks.h libsegvault.a
	$(CC) $(CFLAGS) -I. $(BASE_INCLUDES) -o test_schema_view $(TEST_SVIEW_SRCS) libsegvault.a -lm -pthread

# T1: markdown della chat da solo (altezza misurata = disegnata, codice a capo, UTF-8 intero)
test_sql_text: tests/test_sql_text.c src/app/sql_text.c src/app/sql_text.h libsegvault.a
	$(CC) $(CFLAGS) -I. $(BASE_INCLUDES) -o test_sql_text tests/test_sql_text.c src/app/sql_text.c libsegvault.a -lm -pthread

test_line_edit: tests/test_line_edit.c src/widgets/line_edit.c src/widgets/line_edit.h libsegvault.a
	$(CC) $(CFLAGS) -I. $(BASE_INCLUDES) -o test_line_edit tests/test_line_edit.c src/widgets/line_edit.c src/app/i18n.c src/widgets/widget.c src/widgets/theme.c src/platform/fonts_embed.c libsegvault.a -lm -pthread

test_service: tests/test_service.c src/server/service.c src/server/service.h libsegvault.a
	$(CC) $(CFLAGS) -I. $(BASE_INCLUDES) -o test_service tests/test_service.c src/server/service.c libsegvault.a -lm -pthread

test_dock: tests/test_dock.c src/widgets/dock.c src/widgets/dock.h
	$(CC) $(CFLAGS) -I. $(BASE_INCLUDES) -o test_dock tests/test_dock.c src/widgets/dock.c

test_chat_md: tests/test_chat_md.c src/widgets/chat_md.c src/widgets/chat_md.h libsegvault.a
	$(CC) $(CFLAGS) -I. $(BASE_INCLUDES) -o test_chat_md tests/test_chat_md.c src/widgets/chat_md.c src/app/i18n.c src/app/sql_text.c src/widgets/widget.c src/widgets/theme.c src/platform/fonts_embed.c libsegvault.a -lm -pthread

test_settings: tests/test_settings.c src/widgets/settings.c src/widgets/settings.h libsegvault.a
	$(CC) $(CFLAGS) -I. $(BASE_INCLUDES) -o test_settings tests/test_settings.c libsegvault.a -lm -pthread

TEST_LEARN_SRCS = tests/test_learn_view.c src/app/db_tools.c src/app/i18n.c src/app/mysql_import.c src/app/sql_import.c src/app/gunzip.c src/app/sql_dump.c src/app/grid_edit.c src/app/sql_text.c src/widgets/textbox.c src/widgets/table_view.c src/widgets/widget.c src/widgets/theme.c src/platform/fonts_embed.c

# Pagina Learn: risposta che torna nello script, correzione, suggerimento, avanzamento salvato
test_learn_view: $(TEST_LEARN_SRCS) src/widgets/learn_view.c src/widgets/learn_view.h libsegvault.a
	$(CC) $(CFLAGS) -I. $(BASE_INCLUDES) -o test_learn_view $(TEST_LEARN_SRCS) libsegvault.a -lm -pthread

TEST_SITES_VIEW_SRCS = tests/test_sites_view.c src/widgets/theme.c src/widgets/line_edit.c src/widgets/widget.c src/widgets/folder_pick.c src/app/grid_edit.c src/app/sql_text.c src/app/i18n.c src/app/sites.c src/app/migrate.c src/app/migrate_db.c src/app/remote_db.c src/app/sql_import.c src/app/mysql_import.c src/app/gunzip.c src/app/sql_dump.c src/app/devtools.c src/platform/fonts_embed.c src/server/fastcgi.c src/server/json.c src/server/mysql_client.c src/server/procs.c

# Finestra Nuovo sito: i testi restano dentro le schede dei tipi di sito, a ogni misura e in italiano
test_sites_view: $(TEST_SITES_VIEW_SRCS) src/widgets/sites_view.c src/widgets/sites_view.h src/app/i18n_it.inc libsegvault.a
	$(CC) $(CFLAGS) -I. $(BASE_INCLUDES) -o test_sites_view $(TEST_SITES_VIEW_SRCS) libsegvault.a -lm -pthread

TEST_MIGRATE_SRCS = tests/test_migrate.c src/app/migrate.c src/app/migrate_db.c src/server/mysql_client.c src/app/sites.c src/app/sql_import.c src/app/mysql_import.c src/app/gunzip.c src/app/sql_text.c
test_migrate: $(TEST_MIGRATE_SRCS) src/app/migrate.h src/app/sites.h libsegvault.a segvault-server
	$(CC) $(CFLAGS) -I. $(BASE_INCLUDES) -o test_migrate $(TEST_MIGRATE_SRCS) libsegvault.a -lm -pthread

TEST_SITES_SRCS = tests/test_sites.c src/app/sites.c $(ENGINE_SRCS)

test_i18n: tests/test_i18n.c src/app/i18n.c src/app/i18n.h src/app/i18n_it.inc src/app/sql_explain.c
	$(CC) $(CFLAGS) -I. -o test_i18n tests/test_i18n.c src/app/i18n.c src/app/sql_explain.c

test_sites: $(TEST_SITES_SRCS) src/app/sites.h libsegvault.a
	$(CC) $(CFLAGS) -I. $(BASE_INCLUDES) -o test_sites $(filter-out $(ENGINE_SRCS),$(TEST_SITES_SRCS)) libsegvault.a -lm -pthread

# strumenti di sviluppo: versioni, gestore di pacchetti, comandi d'installazione
test_devtools: tests/test_devtools.c src/app/devtools.c src/app/assistant.c src/app/devtools.h src/app/assistant.h src/app/sites.c src/app/sites.h src/server/json.c src/server/procs.c libsegvault.a
	$(CC) $(CFLAGS) -I. $(BASE_INCLUDES) -o test_devtools tests/test_devtools.c src/app/devtools.c src/app/assistant.c src/app/sites.c src/server/json.c src/server/procs.c libsegvault.a -lm -pthread

TEST_TOOLS_SRCS = tests/test_db_tools.c src/app/db_tools.c src/app/i18n.c src/app/mysql_import.c src/app/sql_import.c src/app/gunzip.c src/app/sql_dump.c src/app/grid_edit.c src/app/sql_text.c $(ENGINE_SRCS)

# ricerca in tutto il database e panoramica delle tabelle
test_db_tools: $(TEST_TOOLS_SRCS) src/app/db_tools.h libsegvault.a
	$(CC) $(CFLAGS) -I. $(BASE_INCLUDES) -o test_db_tools $(filter-out $(ENGINE_SRCS),$(TEST_TOOLS_SRCS)) libsegvault.a -lm -pthread

# encoder PNG (esportazione del diagramma)
test_png: tests/test_png.c src/app/png_write.c src/app/png_write.h
	$(CC) $(CFLAGS) -I. $(BASE_INCLUDES) -o test_png tests/test_png.c src/app/png_write.c

TEST_AUTH_SRCS = tests/test_auth.c $(ENGINE_SRCS)

# utenti e permessi
test_auth: $(TEST_AUTH_SRCS) src/bridge/auth.h libsegvault.a
	$(CC) $(CFLAGS) -I. $(BASE_INCLUDES) -o test_auth $(filter-out $(ENGINE_SRCS),$(TEST_AUTH_SRCS)) libsegvault.a -lm -pthread

TEST_SESS_SRCS = tests/test_sessions.c $(ENGINE_SRCS)

# sessioni: stato separato e proprietario unico delle transazioni
test_sessions: $(TEST_SESS_SRCS) libsegvault.a
	$(CC) $(CFLAGS) -I. $(BASE_INCLUDES) -o test_sessions $(filter-out $(ENGINE_SRCS),$(TEST_SESS_SRCS)) libsegvault.a -lm -pthread

TEST_PAR_SRCS = tests/test_parallel.c $(ENGINE_SRCS)

# letture in parallelo (anche con ThreadSanitizer: make test-tsan)
test_parallel: $(TEST_PAR_SRCS) libsegvault.a
	$(CC) $(CFLAGS) -I. $(BASE_INCLUDES) -o test_parallel $(filter-out $(ENGINE_SRCS),$(TEST_PAR_SRCS)) libsegvault.a -lm -pthread

test-tsan: $(TEST_PAR_SRCS) $(TEST_PHP_SRCS) $(TEST_SESS_SRCS) $(TEST_SERVER_SRCS) $(TEST_DUR_SRCS) $(TEST_BLR_SRCS) $(TEST_H2_SRCS)
	$(CC) -std=c11 -D_GNU_SOURCE -g -O1 -fsanitize=thread -I. $(BASE_INCLUDES) -o test_parallel_tsan $(TEST_PAR_SRCS) -lm -pthread
	./test_parallel_tsan
	$(CC) -std=c11 -D_GNU_SOURCE -g -O1 -fsanitize=thread -I. $(BASE_INCLUDES) -o test_php_tsan $(TEST_PHP_SRCS) -lm -pthread -ldl
	./test_php_tsan
	$(CC) -std=c11 -D_GNU_SOURCE -g -O1 -fsanitize=thread -I. $(BASE_INCLUDES) -o test_sessions_tsan $(TEST_SESS_SRCS) -lm -pthread
	./test_sessions_tsan
	$(CC) -std=c11 -D_GNU_SOURCE -g -O1 -fsanitize=thread -I. $(BASE_INCLUDES) -o test_server_tsan $(TEST_SERVER_SRCS) -lm -pthread -ldl
	./test_server_tsan
	$(CC) -std=c11 -D_GNU_SOURCE -g -O1 -fsanitize=thread -I. $(BASE_INCLUDES) -o test_web_tsan $(TEST_WEB_SRCS) -lm -pthread -ldl
	./test_web_tsan
	$(CC) -std=c11 -D_GNU_SOURCE -g -O1 -fsanitize=thread -I. $(BASE_INCLUDES) -o test_redis_tsan $(TEST_REDIS_SRCS) -lm -pthread -ldl
	./test_redis_tsan
	$(CC) -std=c11 -D_GNU_SOURCE -g -O1 -fsanitize=thread -I. $(BASE_INCLUDES) -o test_mysql_tsan tests/test_mysql.c $(ENGINE_SRCS) -lm -pthread
	./test_mysql_tsan
	$(CC) -std=c11 -D_GNU_SOURCE -g -O1 -fsanitize=thread -I. $(BASE_INCLUDES) -o test_h2_tsan $(TEST_H2_SRCS) -lm -pthread
	./test_h2_tsan
	$(CC) -std=c11 -D_GNU_SOURCE -g -O1 -fsanitize=thread -DSV_FAULT_INJECTION -I. $(BASE_INCLUDES) -o test_durability_tsan $(TEST_DUR_SRCS) -lm -pthread
	./test_durability_tsan
	$(CC) -std=c11 -D_GNU_SOURCE -g -O1 -fsanitize=thread -I. $(BASE_INCLUDES) -o test_binlog_rows_tsan $(TEST_BLR_SRCS) -lm -pthread
	./test_binlog_rows_tsan

# P4.23: le suite del server con la guardia di rete (tests/netguard.c): nessun traffico fuori dal loopback
test-offline: test_server test_web test_mail test_redis test_tls test_h2 test_php test_sessions test_mysql tests/netguard.c
	sh tests/check_offline.sh

# B3: chiudere durante uno statement lungo toglie subito la finestra dallo schermo
test-close: full tests/xmapped.c
	sh tests/check_close.sh

# T2: la chat a schermo con un finto modello locale: bolla, puntini, blocco SQL, bordo trascinato
test-chat: full
	python3 -I tests/check_chat.py

# U2: un lettore di schermo (AT-SPI) vede e preme bottoni e schede
test-a11y: full
	sh tests/check_a11y.sh

TEST_MY_SRCS = tests/test_mysql_import.c src/app/mysql_import.c src/app/sql_import.c src/app/gunzip.c src/app/sql_dump.c src/app/grid_edit.c src/app/sql_text.c $(ENGINE_SRCS)

# import dei dump di MySQL
test_mysql_import: $(TEST_MY_SRCS) src/app/mysql_import.h libsegvault.a
	$(CC) $(CFLAGS) -I. $(BASE_INCLUDES) -o test_mysql_import $(filter-out $(ENGINE_SRCS),$(TEST_MY_SRCS)) libsegvault.a -lm -pthread

TEST_OVF_SRCS = tests/test_overflow.c $(ENGINE_SRCS)
TEST_BK_SRCS = tests/test_backup.c $(ENGINE_SRCS)
TEST_BLR_SRCS = tests/test_binlog_rows.c $(ENGINE_SRCS)
TEST_H2_SRCS = tests/test_h2.c src/server/h2.c src/server/json.c

# HTTP/2 a livello di frame: intestazioni malformate, rapid reset, fiume di PING
test_h2: $(TEST_H2_SRCS) src/server/h2.h
	$(CC) $(CFLAGS) -I. $(BASE_INCLUDES) -o test_h2 $(TEST_H2_SRCS) -lm -pthread

# codice solo Windows (offset a 64 bit, MoveFileEx, motore): cross-compilato, eseguito con wine (o su Windows)
WIN_RUN ?= WINEDEBUG=-all DISPLAY= wine   # su Windows (MSYS2): make test-win WIN_CC=gcc WIN_RUN=
test-win: tests/test_win.c $(ENGINE_SRCS)
	$(WIN_CC) -std=c11 -D_GNU_SOURCE -O1 $(WIN_EXTRA) -I. $(BASE_INCLUDES) -o test_win.exe tests/test_win.c $(ENGINE_SRCS) -static $(WIN_STACK) -lws2_32 -ladvapi32
	cd /tmp && $(WIN_RUN) $(CURDIR)/test_win.exe

# U7: Narrator vede bottoni, schede e campi di segvault.exe via UI Automation (wine vuole un DISPLAY: niente DISPLAY= qui)
UIA_RUN ?= WINEDEBUG=-all wine   # su Windows (MSYS2): make test-uia WIN_CC=gcc UIA_RUN=
test-uia: tests/check_uia.c windows
	$(WIN_CC) -std=c11 -O1 -o check_uia.exe tests/check_uia.c -static -lole32 -loleaut32 -luuid
	$(UIA_RUN) ./check_uia.exe ./segvault.exe

# fuzzer mutazionale sotto ASan + UBSan: make fuzz [FUZZ_TARGET=sql|json|...|vhosts|all, elenco in tests/fuzz/fuzz.c] [FUZZ_SECS=60]
FUZZ_TARGET ?= all
FUZZ_SECS ?= 60
FUZZ_SRCS = tests/fuzz/fuzz.c src/server/server.c src/server/mysql_server.c src/server/api.c src/server/sql_json.c src/server/web.c src/server/admin.c src/server/manifest.c src/server/login.c src/server/json.c src/server/mysql_wire.c src/server/fastcgi.c src/server/proxy.c \
            src/server/mail.c src/server/live.c src/server/procs.c src/server/port_owner.c src/server/resp.c src/server/rewrite.c src/server/cgi.c src/server/tls.c src/server/h2.c src/app/png_write.c \
            src/app/sql_text.c src/app/csv_import.c src/app/migrate.c src/app/sites.c $(ENGINE_SRCS)
fuzz_sv: $(FUZZ_SRCS)
	$(CC) -std=c11 -D_GNU_SOURCE -D_FILE_OFFSET_BITS=64 -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=undefined -I. $(BASE_INCLUDES) -o fuzz_sv $(FUZZ_SRCS) -lsqlite3 -lm -pthread -ldl

fuzz: fuzz_sv
	./fuzz_sv $(FUZZ_TARGET) $(FUZZ_SECS)

TEST_DUR_SRCS = tests/test_durability.c $(ENGINE_SRCS)

# durabilità: errori di scrittura / fsync iniettati e arresti a metà di ROLLBACK e recupero
test_durability: $(TEST_DUR_SRCS) src/platform_compat.h src/tx/wal.h
	$(CC) $(CFLAGS) -DSV_FAULT_INJECTION -I. $(BASE_INCLUDES) -o test_durability $(TEST_DUR_SRCS) -lm -pthread

TEST_EXP_SRCS = tests/test_export.c src/app/export_bin.c src/app/result_export.c src/app/grid_edit.c $(ENGINE_SRCS)

test_export: $(TEST_EXP_SRCS) libsegvault.a
	$(CC) $(CFLAGS) -I. $(BASE_INCLUDES) -o test_export $(filter-out $(ENGINE_SRCS),$(TEST_EXP_SRCS)) libsegvault.a -lm -pthread


test_backup: $(TEST_BK_SRCS) libsegvault.a
	$(CC) $(CFLAGS) -I. $(BASE_INCLUDES) -o test_backup $(filter-out $(ENGINE_SRCS),$(TEST_BK_SRCS)) libsegvault.a -lm -pthread

test_binlog_rows: $(TEST_BLR_SRCS) libsegvault.a
	$(CC) $(CFLAGS) -I. $(BASE_INCLUDES) -o test_binlog_rows $(filter-out $(ENGINE_SRCS),$(TEST_BLR_SRCS)) libsegvault.a -lm -pthread


# righe grandi (pagine di overflow), anche dopo ROLLBACK, riavvio e crash
test_overflow: $(TEST_OVF_SRCS) libsegvault.a
	$(CC) $(CFLAGS) -I. $(BASE_INCLUDES) -o test_overflow $(filter-out $(ENGINE_SRCS),$(TEST_OVF_SRCS)) libsegvault.a -lm -pthread

TEST_GRID_SRCS = tests/test_grid_edit.c src/app/grid_edit.c $(ENGINE_SRCS)

# modifica dei dati nella griglia: SQL generato ed eseguito sul motore
test_grid_edit: $(TEST_GRID_SRCS) src/app/grid_edit.h libsegvault.a
	$(CC) $(CFLAGS) -I. $(BASE_INCLUDES) -o test_grid_edit $(filter-out $(ENGINE_SRCS),$(TEST_GRID_SRCS)) libsegvault.a -lm -pthread

TEST_SERVER_SRCS = tests/test_server.c src/server/server.c src/server/mysql_server.c src/server/api.c src/server/sql_json.c src/server/web.c src/server/admin.c src/server/manifest.c src/server/login.c src/server/json.c src/server/mysql_wire.c src/server/fastcgi.c src/server/proxy.c src/server/mail.c src/server/live.c src/server/procs.c src/server/port_owner.c src/server/resp.c src/server/rewrite.c src/server/cgi.c src/server/tls.c src/server/h2.c src/app/png_write.c src/app/sql_text.c src/server/mysql_client.c src/app/remote_db.c $(ENGINE_SRCS)

# il server HTTP: richieste reali su un socket locale
test_server: $(TEST_SERVER_SRCS) src/server/server.h src/server/json.h libsegvault.a
	$(CC) $(CFLAGS) -I. $(BASE_INCLUDES) -o test_server $(filter-out $(ENGINE_SRCS),$(TEST_SERVER_SRCS)) libsegvault.a -lm -pthread -ldl

TEST_WEB_SRCS = tests/test_web.c src/server/server.c src/server/mysql_server.c src/server/api.c src/server/sql_json.c src/server/web.c src/server/admin.c src/server/manifest.c src/server/login.c src/server/json.c src/server/mysql_wire.c src/server/fastcgi.c src/server/proxy.c src/server/mail.c src/server/live.c src/server/procs.c src/server/port_owner.c src/server/resp.c src/server/rewrite.c src/server/cgi.c src/server/tls.c src/server/h2.c src/app/png_write.c src/app/sql_text.c $(ENGINE_SRCS)

# siti per nome, cruscotto, elenco dei file, reverse proxy (anche WebSocket)
test_web: $(TEST_WEB_SRCS) src/server/server.h src/server/proxy.h libsegvault.a
	$(CC) $(CFLAGS) -I. $(BASE_INCLUDES) -o test_web $(filter-out $(ENGINE_SRCS),$(TEST_WEB_SRCS)) libsegvault.a -lm -pthread -ldl

TEST_MAIL_SRCS = tests/test_mail.c src/server/server.c src/server/mysql_server.c src/server/api.c src/server/sql_json.c src/server/web.c src/server/admin.c src/server/manifest.c src/server/login.c src/server/json.c src/server/mysql_wire.c src/server/fastcgi.c src/server/proxy.c src/server/mail.c src/server/live.c src/server/procs.c src/server/port_owner.c src/server/resp.c src/server/rewrite.c src/server/cgi.c src/server/tls.c src/server/h2.c src/app/png_write.c src/app/sql_text.c $(ENGINE_SRCS)

# Redis compatibile (P4.11): tipi, scadenze, pipeline, BLPOP, MULTI / WATCH, pub/sub, tetto di memoria
TEST_REDIS_SRCS = $(subst tests/test_mail.c,tests/test_redis.c,$(TEST_MAIL_SRCS))
test_redis: $(TEST_REDIS_SRCS) src/server/server.h src/server/resp.h libsegvault.a
	$(CC) $(CFLAGS) -I. $(BASE_INCLUDES) -o test_redis $(filter-out $(ENGINE_SRCS),$(TEST_REDIS_SRCS)) libsegvault.a -lm -pthread -ldl

# cattura delle email: SMTP, MIME, pagine e API, sendmail, mail() di PHP
test_mail: $(TEST_MAIL_SRCS) src/server/server.h src/server/mail.h libsegvault.a
	$(CC) $(CFLAGS) -I. $(BASE_INCLUDES) -o test_mail $(filter-out $(ENGINE_SRCS),$(TEST_MAIL_SRCS)) libsegvault.a -lm -pthread -ldl

TEST_TLS_SRCS = tests/test_tls.c src/server/server.c src/server/mysql_server.c src/server/api.c src/server/sql_json.c src/server/web.c src/server/admin.c src/server/manifest.c src/server/login.c src/server/json.c src/server/mysql_wire.c src/server/fastcgi.c src/server/proxy.c src/server/mail.c src/server/live.c src/server/procs.c src/server/port_owner.c src/server/resp.c src/server/rewrite.c src/server/cgi.c src/server/tls.c src/server/h2.c src/app/png_write.c src/app/sql_text.c $(ENGINE_SRCS)

# HTTPS e HTTP/2 (client: curl; saltato senza curl o OpenSSL)
test_tls: $(TEST_TLS_SRCS) src/server/server.h src/server/tls.h src/server/h2.h libsegvault.a
	$(CC) $(CFLAGS) -I. $(BASE_INCLUDES) -o test_tls $(filter-out $(ENGINE_SRCS),$(TEST_TLS_SRCS)) libsegvault.a -lm -pthread -ldl

TEST_PHP_SRCS = tests/test_php.c src/server/server.c src/server/mysql_server.c src/server/api.c src/server/sql_json.c src/server/web.c src/server/admin.c src/server/manifest.c src/server/login.c src/server/json.c src/server/mysql_wire.c src/server/fastcgi.c src/server/proxy.c src/server/mail.c src/server/live.c src/server/procs.c src/server/port_owner.c src/server/resp.c src/server/rewrite.c src/server/cgi.c src/server/tls.c src/server/h2.c src/app/png_write.c src/app/sql_text.c $(ENGINE_SRCS)

# PHP via FastCGI: il test fa anche da php-cgi finto (e prova quello vero se è installato)
test_php: $(TEST_PHP_SRCS) src/server/server.h src/server/fastcgi.h src/server/json.h libsegvault.a
	$(CC) $(CFLAGS) -I. $(BASE_INCLUDES) -o test_php $(filter-out $(ENGINE_SRCS),$(TEST_PHP_SRCS)) libsegvault.a -lm -pthread -ldl

# gli script di examples/ eseguiti come nell'editor
test_examples: $(EXAMPLES_TEST_SRCS) src/app/db_tools.h $(wildcard examples/*.sql) libsegvault.a
	$(CC) $(CFLAGS) -I. $(INCLUDES) -o test_examples $(filter-out $(ENGINE_SRCS),$(EXAMPLES_TEST_SRCS)) libsegvault.a -lm -pthread

# compatibilità con il dialetto di MySQL (applicazioni PHP: WordPress, Laravel, ...)
test_mysql: tests/test_mysql.c libsegvault.a
	$(CC) $(CFLAGS) -I. $(INCLUDES) -o test_mysql tests/test_mysql.c libsegvault.a -lm -pthread

test_sql: $(SQL_TEST_SRCS) libsegvault.a
	$(CC) $(CFLAGS) -I. $(INCLUDES) -o test_sql $(filter-out $(ENGINE_SRCS),$(SQL_TEST_SRCS)) libsegvault.a -lm -pthread

test_btree: $(BTREE_TEST_SRCS)
	$(CC) $(CFLAGS) -I. $(INCLUDES) -o test_btree $(BTREE_TEST_SRCS) -lm

# test del motore con AddressSanitizer + UndefinedBehaviorSanitizer: fallisce su accessi fuori
# memoria, use-after-free, leak e comportamenti indefiniti (es. letture disallineate)
test-asan: tests/test_engine.c $(ENGINE_SRCS) src/app/csv_import.c
	$(CC) -std=c11 -D_GNU_SOURCE -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer \
		$(INCLUDES) -o test_engine_asan tests/test_engine.c $(ENGINE_SRCS) src/app/csv_import.c -lm -pthread
	$(CC) -std=c11 -D_GNU_SOURCE -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer \
		-I. $(INCLUDES) -o test_btree_asan $(BTREE_TEST_SRCS) -lm
	ASAN_OPTIONS=detect_leaks=1 ./test_btree_asan
	$(CC) -std=c11 -D_GNU_SOURCE -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer \
		-I. $(INCLUDES) -o test_sql_asan $(SQL_TEST_SRCS) -lm -pthread
	$(CC) -std=c11 -D_GNU_SOURCE -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer \
		-I. $(INCLUDES) -o test_examples_asan $(EXAMPLES_TEST_SRCS) -lm -pthread
	ASAN_OPTIONS=detect_leaks=1 ./test_engine_asan
	ASAN_OPTIONS=detect_leaks=1 ./test_sql_asan
	ASAN_OPTIONS=detect_leaks=1 ./test_examples_asan
	$(CC) -std=c11 -D_GNU_SOURCE -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer \
		-I. $(BASE_INCLUDES) -o test_server_asan $(TEST_SERVER_SRCS) -lm -pthread -ldl
	ASAN_OPTIONS=detect_leaks=1 ./test_server_asan

	$(CC) -std=c11 -D_GNU_SOURCE -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer \
		-I. $(BASE_INCLUDES) -o test_php_asan $(TEST_PHP_SRCS) -lm -pthread -ldl
	ASAN_OPTIONS=detect_leaks=1 ./test_php_asan
	$(CC) -std=c11 -D_GNU_SOURCE -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer \
		-I. $(BASE_INCLUDES) -o test_grid_edit_asan $(TEST_GRID_SRCS) -lm -pthread
	ASAN_OPTIONS=detect_leaks=1 ./test_grid_edit_asan
	$(CC) -std=c11 -D_GNU_SOURCE -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer \
		-I. $(BASE_INCLUDES) -o test_table_design_asan $(TEST_DESIGN_SRCS) -lm -pthread
	ASAN_OPTIONS=detect_leaks=1 ./test_table_design_asan
	$(CC) -std=c11 -D_GNU_SOURCE -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer \
		-I. $(BASE_INCLUDES) -o test_schema_model_asan $(TEST_SCHEMA_SRCS) -lm -pthread
	ASAN_OPTIONS=detect_leaks=1 ./test_schema_model_asan
	$(CC) -std=c11 -D_GNU_SOURCE -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer \
		-I. $(BASE_INCLUDES) -o test_db_tools_asan $(TEST_TOOLS_SRCS) -lm -pthread
	ASAN_OPTIONS=detect_leaks=1 ./test_db_tools_asan
	$(CC) -std=c11 -D_GNU_SOURCE -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer \
		-I. $(BASE_INCLUDES) -o test_png_asan tests/test_png.c src/app/png_write.c
	ASAN_OPTIONS=detect_leaks=1 ./test_png_asan
	$(CC) -std=c11 -D_GNU_SOURCE -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer \
		-I. $(BASE_INCLUDES) -o test_auth_asan $(TEST_AUTH_SRCS) -lm -pthread
	ASAN_OPTIONS=detect_leaks=1 ./test_auth_asan
	$(CC) -std=c11 -D_GNU_SOURCE -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer \
		-I. $(BASE_INCLUDES) -o test_sessions_asan $(TEST_SESS_SRCS) -lm -pthread
	ASAN_OPTIONS=detect_leaks=1 ./test_sessions_asan
	$(CC) -std=c11 -D_GNU_SOURCE -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer \
		-I. $(BASE_INCLUDES) -o test_parallel_asan $(TEST_PAR_SRCS) -lm -pthread
	ASAN_OPTIONS=detect_leaks=1 ./test_parallel_asan
	$(CC) -std=c11 -D_GNU_SOURCE -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer \
		-I. $(BASE_INCLUDES) -o test_mysql_import_asan $(TEST_MY_SRCS) -lm -pthread
	ASAN_OPTIONS=detect_leaks=1 ./test_mysql_import_asan
	$(CC) -std=c11 -D_GNU_SOURCE -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer \
		-I. $(BASE_INCLUDES) -o test_overflow_asan $(TEST_OVF_SRCS) -lm -pthread
	ASAN_OPTIONS=detect_leaks=1 ./test_overflow_asan
	$(CC) -std=c11 -D_GNU_SOURCE -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer \
		-I. $(BASE_INCLUDES) -o test_backup_asan $(TEST_BK_SRCS) -lm -pthread
	ASAN_OPTIONS=detect_leaks=1 ./test_backup_asan
	$(CC) -std=c11 -D_GNU_SOURCE -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer \
		-I. $(BASE_INCLUDES) -o test_export_asan $(TEST_EXP_SRCS) -lm -pthread
	ASAN_OPTIONS=detect_leaks=1 ./test_export_asan
	$(CC) -std=c11 -D_GNU_SOURCE -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer \
		-I. $(BASE_INCLUDES) -o test_mysql_asan tests/test_mysql.c $(ENGINE_SRCS) -lm -pthread
	ASAN_OPTIONS=detect_leaks=1 ./test_mysql_asan
	$(CC) -std=c11 -D_GNU_SOURCE -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer \
		-I. $(BASE_INCLUDES) -o test_web_asan $(TEST_WEB_SRCS) -lm -pthread -ldl
	ASAN_OPTIONS=detect_leaks=1 ./test_web_asan
	$(CC) -std=c11 -D_GNU_SOURCE -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer \
		-I. $(BASE_INCLUDES) -o test_mail_asan $(TEST_MAIL_SRCS) -lm -pthread -ldl
	ASAN_OPTIONS=detect_leaks=1 ./test_mail_asan
	$(CC) -std=c11 -D_GNU_SOURCE -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer \
		-I. $(BASE_INCLUDES) -o test_redis_asan $(TEST_REDIS_SRCS) -lm -pthread -ldl
	ASAN_OPTIONS=detect_leaks=1 ./test_redis_asan
	$(CC) -std=c11 -D_GNU_SOURCE -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer \
		-I. $(BASE_INCLUDES) -o test_tls_asan $(TEST_TLS_SRCS) -lm -pthread -ldl
	ASAN_OPTIONS=detect_leaks=1 ./test_tls_asan
	$(CC) -std=c11 -D_GNU_SOURCE -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer \
		-I. $(BASE_INCLUDES) -o test_h2_asan $(TEST_H2_SRCS) -lm -pthread
	ASAN_OPTIONS=detect_leaks=1 ./test_h2_asan
	$(CC) -std=c11 -D_GNU_SOURCE -D_FILE_OFFSET_BITS=64 -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer \
		-DSV_FAULT_INJECTION -I. $(BASE_INCLUDES) -o test_durability_asan $(TEST_DUR_SRCS) -lm -pthread
	ASAN_OPTIONS=detect_leaks=1 ./test_durability_asan
	$(CC) -std=c11 -D_GNU_SOURCE -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer \
		-I. $(BASE_INCLUDES) -o test_binlog_rows_asan $(TEST_BLR_SRCS) -lm -pthread
	ASAN_OPTIONS=detect_leaks=1 ./test_binlog_rows_asan
	$(CC) -std=c11 -D_GNU_SOURCE -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer \
		-I. $(BASE_INCLUDES) -o test_decimal_asan tests/test_decimal.c $(ENGINE_SRCS) -lm -pthread
	ASAN_OPTIONS=detect_leaks=1 ./test_decimal_asan build-test-decimal.txt 3000 && python3 tests/check_decimal.py build-test-decimal.txt

# decimali esatti (P1.9): 10 000 espressioni casuali, ricontrollate con il modulo decimal di Python
test_decimal: tests/test_decimal.c libsegvault.a
	$(CC) $(CFLAGS) -I. $(INCLUDES) -o test_decimal tests/test_decimal.c libsegvault.a -lm -pthread

test_engine: tests/test_engine.c src/app/csv_import.c libsegvault.a
	$(CC) $(CFLAGS) $(INCLUDES) -o test_engine tests/test_engine.c src/app/csv_import.c libsegvault.a -lm -pthread

%.o: %.c
	$(CC) $(CFLAGS) $(HARDEN_CFLAGS) $(DEPFLAGS) $(INCLUDES) -c $< -o $@

# ── Cross-compilazione Windows da Linux (MinGW-w64) ──
#   make windows  ->  segvault.exe (statico: basta copiarlo con la cartella assets/)
WIN_CC   ?= x86_64-w64-mingw32-gcc
WIN_SRCS  = src/main.c src/platform/win32.c src/platform/fonts_embed.c $(WIDGET_SRCS) $(NET_SRCS) $(ENGINE_SRCS)
WIN_OBJS  = $(patsubst %.c,build-win/%.o,$(WIN_SRCS))

WIN_SERVER_OBJS = $(patsubst %.c,build-win/%.o,$(SERVER_SRCS))

# stack del thread principale 16 MB come gli altri thread (P3.9: Windows ne dà 1 MB; segvault-server --import e le prime
# query della GUI girano lì, e una ricerca regex o una routine annidata profonda lo esauriva)
WIN_STACK = -Wl,--stack,16777216
WIN_RES ?= $(patsubst %gcc,%windres,$(WIN_CC))
build-win/app_icon.o: src/platform/app_icon.rc assets/images/segvault.ico
	@mkdir -p build-win
	$(WIN_RES) -O coff $< $@
windows: $(WIN_OBJS) $(WIN_SERVER_OBJS) build-win/app_icon.o
	$(WIN_CC) $(CFLAGS) -o segvault.exe $(WIN_OBJS) build-win/app_icon.o -static -mwindows $(WIN_STACK) -lgdi32 -luser32 -lkernel32 -lws2_32 -lshell32 -lcomdlg32 -lole32 -luuid -liphlpapi -ladvapi32 -loleaut32 -lmsimg32
	$(WIN_CC) $(CFLAGS) -o segvault-server.exe $(WIN_SERVER_OBJS) build-win/app_icon.o -static $(WIN_STACK) -lws2_32 -liphlpapi -ladvapi32
	@echo "=== Windows build: segvault.exe, segvault-server.exe ==="

# printf C99 di MinGW (%zu, %lld anche con la msvcrt di Ubuntu); i "may be truncated" di GCC 13 MinGW sono snprintf
# che troncano apposta
WIN_EXTRA = -D__USE_MINGW_ANSI_STDIO=1 -Wno-format-truncation

build-win/%.o: %.c
	@mkdir -p $(dir $@)
	$(WIN_CC) $(CFLAGS) $(WIN_EXTRA) $(DEPFLAGS) $(BASE_INCLUDES) -c $< -o $@

clean:
	$(RM) $(FULL_OBJS) $(FULL_OBJS:.o=.d) $(OUT) test_engine test_engine_asan test_btree test_btree_asan test_sql test_sql_asan bench_sql bench_suite test_decimal test_decimal_asan test_strbuf build-test-decimal.txt test_examples test_examples_asan
	$(RM) segvault-server segvault-server.exe libsegvault.a test_server test_server_asan test_web test_mail test_tls test_mysql test_php test_php_asan test_php_tsan test_textbox test_redis test_redis_asan test_redis_tsan test_grid_edit test_grid_edit_asan test_table_design test_table_design_asan test_schema_model test_schema_model_asan test_schema_view test_learn_view test_sites_view test_chat_md test_dock test_sql_text test_line_edit test_service test_settings test_db_tools test_db_tools_asan test_sites test_devtools test_migrate test_i18n test_png test_png_asan test_auth test_auth_asan test_sessions test_sessions_asan test_parallel test_parallel_asan test_parallel_tsan test_sessions_tsan test_mysql_import test_mysql_import_asan test_overflow test_overflow_asan test_backup test_backup_asan test_binlog_rows test_export test_export_asan test_durability test_durability_asan test_h2 test_h2_asan test_mysql_asan test_web_asan test_mail_asan test_tls_asan test_server_tsan test_web_tsan test_mysql_tsan test_h2_tsan test_durability_tsan test_binlog_rows_tsan test_win.exe test_platform fuzz_sv libnetguard.so
	$(RM) -r obj build-win build-server build-so build-dist dist build-cov
	$(RM) libsegvault.so bindings/node/segvault.node

-include $(FULL_OBJS:.o=.d) $(WIN_OBJS:.o=.d) $(SERVER_OBJS:.o=.d) $(WIN_SERVER_OBJS:.o=.d) $(SO_OBJS:.o=.d)

# ── benchmark del motore (schema universitario, righe configurabili: ./bench_sql 100000) ──
bench_sql: bench/bench.c $(ENGINE_SRCS)
	$(CC) $(CFLAGS) -I. $(INCLUDES) -o bench_sql bench/bench.c $(ENGINE_SRCS) -lm -pthread

# ── benchmark confrontato (P3.6): gli stessi scenari su SegVault e SQLite (e PDO sul protocollo MySQL),
#    3 esecuzioni, la migliore per scenario; tabella e confronto con bench/baseline.json (regressione = SegVault
#    più lento di oltre il 15 % rispetto a SQLite misurato nella stessa esecuzione).
#    make bench | make bench-readme (rigenera la sezione del README) | make bench-baseline | make bench-check (CI)
BENCH_DIR ?= $(CURDIR)/build-bench
# P3.14: bench sul protocollo MySQL contro MariaDB (MARIADB_DIR=archivio binario estratto, vedi bench/wire.sh)
bench_wire: bench/wire.c bench/myclient.h
	$(CC) -std=c11 -O2 -Wall -Wextra -o bench_wire bench/wire.c -pthread

# P3.15: prova di durata con SIGKILL a caso (vedi bench/soak.c e docs/soak-report.md)
bench_soak: bench/soak.c bench/myclient.h
	$(CC) -std=c11 -O2 -Wall -Wextra -o bench_soak bench/soak.c -pthread -lm

# T1: copertura delle righe della suite intera, in una copia dell'albero compilata -O0 --coverage
#     (make -i: un test che fallisce non ferma gli altri); rapporto in build-cov/coverage.txt
COV_CFLAGS = $(filter-out -O2 -D_FORTIFY_SOURCE=2,$(CFLAGS)) -O0 --coverage -DSV_COVERAGE
coverage:
	rm -rf build-cov && mkdir build-cov && git ls-files -z | xargs -0 cp --parents -t build-cov
	-$(MAKE) -C build-cov -i CFLAGS="$(COV_CFLAGS)" test > build-cov/test.log 2>&1
	python3 tools/coverage.py build-cov --check tools/coverage_baseline.json > build-cov/coverage.txt; \
	  rc=$$?; tail -1 build-cov/coverage.txt; grep -c '^make.*Error' build-cov/test.log | sed 's/$$/ errori in build-cov\/test.log/'; exit $$rc
coverage-baseline:
	python3 tools/coverage.py build-cov --save tools/coverage_baseline.json | tail -1

# CR-M6: nessun file di src/ oltre 3 000 righe (anche nella CI)
check-sizes:
	@sh tools/check_sizes.sh

bench-wire: bench_wire segvault-server
	BENCH_DIR=$(BENCH_DIR) bench/wire.sh

bench_suite: bench/suite.c libsegvault.a
	$(CC) $(CFLAGS) -I. $(INCLUDES) -o bench_suite bench/suite.c libsegvault.a -lsqlite3 -lm -pthread

define bench_runs
	@mkdir -p $(BENCH_DIR)
	@for i in 1 2 3; do BENCH_DIR=$(BENCH_DIR) ./bench_suite $(1) --server ./segvault-server > $(BENCH_DIR)/run$$i.json || exit 1; done
endef

bench: bench_suite segvault-server
	$(call bench_runs,)
	python3 bench/compare.py $(BENCH_DIR)/run1.json $(BENCH_DIR)/run2.json $(BENCH_DIR)/run3.json --baseline bench/baseline.json

bench-readme: bench_suite segvault-server
	$(call bench_runs,)
	python3 bench/compare.py $(BENCH_DIR)/run1.json $(BENCH_DIR)/run2.json $(BENCH_DIR)/run3.json --readme README.md

bench-baseline: bench_suite segvault-server
	$(call bench_runs,)
	python3 bench/compare.py $(BENCH_DIR)/run1.json $(BENCH_DIR)/run2.json $(BENCH_DIR)/run3.json --save-baseline bench/baseline.json
	$(call bench_runs,--quick)
	python3 bench/compare.py $(BENCH_DIR)/run1.json $(BENCH_DIR)/run2.json $(BENCH_DIR)/run3.json --save-baseline bench/baseline-quick.json

bench-check: bench_suite segvault-server
	$(call bench_runs,--quick)
	python3 bench/compare.py $(BENCH_DIR)/run1.json $(BENCH_DIR)/run2.json $(BENCH_DIR)/run3.json --baseline bench/baseline-quick.json

# CI (runner GitHub condivisi): fra un'esecuzione e l'altra gli scenari con fsync, più thread o avvio a freddo
# variano fino a 4 volte (misurato su 3 esecuzioni della 1.5.x), quindi bloccano solo gli scenari CPU-bound
# stabili (scarto ≤ 12 %), con tolleranza 25 % contro un baseline registrato su quei runner (bench/baseline-ci.json);
# gli altri si stampano come informazione. Il controllo stretto resta `make bench` sul PC di sviluppo.
BENCH_GATE ?= bulk_load,range_scan,join_group,scan_aggregate,rollback
bench-ci: bench_suite segvault-server
	$(call bench_runs,--quick)
	python3 bench/compare.py $(BENCH_DIR)/run1.json $(BENCH_DIR)/run2.json $(BENCH_DIR)/run3.json --baseline bench/baseline-ci.json \
		--tolerance 0.25 --gate $(BENCH_GATE) $(if $(GITHUB_STEP_SUMMARY),--summary $(GITHUB_STEP_SUMMARY))

# i font sono dentro l'eseguibile (.incbin): si ricompila se cambiano
src/platform/fonts_embed.o build-win/src/platform/fonts_embed.o: $(wildcard assets/fonts/*.ttf) src/platform/app_icon.h
src/app/sample_db.o build-win/src/app/sample_db.o: examples/01_universita.sql examples/06_negozio.sql examples/07_noleggio.sql

# ── eseguibili pronti da scaricare: make dist → dist/ (allegati alla release, non nel repository) ──
# Linux: l'app desktop e il server usano le librerie del sistema (glibc 2.38+; HTTPS carica OpenSSL
# all'avvio, cosa che un eseguibile statico non può fare); segvault-server-static va su ogni Linux
# x86-64, senza HTTPS. Windows 10 / 11: nessuna DLL da installare (HTTPS usa quelle di PHP).
# I font sono dentro gli eseguibili. dist/SHA256SUMS contiene le somme di tutti i file.
WIN_STRIP ?= x86_64-w64-mingw32-strip
VERSION := $(shell sed -n 's/.*SV_VERSION_STR *"\(.*\)".*/\1/p' include/common.h)
PKG_WIN := SegVault-$(VERSION)-windows-x86_64
PKG_LIN := SegVault-$(VERSION)-linux-x86_64
dist: all windows
	$(RM) -r dist build-dist
	@mkdir -p dist
	strip -o dist/segvault segvault
	strip -o dist/segvault-server segvault-server
	$(CC) -O2 -static -o dist/segvault-server-static $(SERVER_OBJS) -lm -pthread -ldl 2>/dev/null
	strip dist/segvault-server-static
	$(WIN_STRIP) -o dist/segvault.exe segvault.exe
	$(WIN_STRIP) -o dist/segvault-server.exe segvault-server.exe
	mkdir -p build-dist/$(PKG_WIN)/php build-dist/$(PKG_LIN)
	cp dist/segvault.exe dist/segvault-server.exe build-dist/$(PKG_WIN)/
	for f in packaging/windows/*.cmd packaging/README.txt; do sed 's/$$/\r/' "$$f" > build-dist/$(PKG_WIN)/$$(basename "$$f"); done
	printf 'Run get-php.cmd (next to segvault.exe) to download PHP here, or extract any PHP for Windows (Non Thread Safe, x64) into this folder.\r\n' > build-dist/$(PKG_WIN)/php/README.txt
	cp -r packaging/www build-dist/$(PKG_WIN)/www
	cp dist/segvault dist/segvault-server packaging/linux/start-server.sh packaging/README.txt build-dist/$(PKG_LIN)/
	cp -r packaging/www build-dist/$(PKG_LIN)/www
	for d in build-dist/$(PKG_WIN) build-dist/$(PKG_LIN); do cp LICENSE NOTICE assets/fonts/OFL-*.txt "$$d"/; done
	cd build-dist && bsdtar -a -cf ../dist/$(PKG_WIN).zip $(PKG_WIN) && tar -czf ../dist/$(PKG_LIN).tar.gz $(PKG_LIN)
	cd dist && sha256sum segvault segvault-server segvault-server-static segvault.exe segvault-server.exe $(PKG_WIN).zip $(PKG_LIN).tar.gz > SHA256SUMS
	@echo "=== dist/: eseguibili, $(PKG_WIN).zip, $(PKG_LIN).tar.gz, SHA256SUMS (da allegare alla release) ==="

# PD3: deb (e rpm se c'è rpmbuild), manifest di Scoop e winget, dagli eseguibili di dist/
packages: dist
	sh tools/make_packages.sh $(VERSION)
