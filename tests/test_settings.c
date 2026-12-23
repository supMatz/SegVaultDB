// AS1: le impostazioni dell'assistente tornano da settings.ini; la chiave solo in assistant.key (0600)
#include "src/widgets/settings.c"
#include "harness.h"
#include <sys/stat.h>

// i temi disegnano: qui basta il nome
static const Theme g_one = { .name = "Dark" };
int theme_count(void) { return 1; }
const Theme* theme_get(int i) { (void)i; return &g_one; }

static bool file_has(const char* path, const char* s) {
    char buf[8192] = {0};
    FILE* f = fopen(path, "r");
    if (!f) return false;
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    buf[n] = '\0';
    fclose(f);
    return strstr(buf, s) != NULL;
}

int main(void) {
    test_enter_tmpdir();
    settings_init();
    CHECK(g_settings.assist_provider == AP_NONE && !g_settings.assist_model[0], "nothing preset");
    g_settings.assist_provider = AP_LOCAL;
    snprintf(g_settings.assist_model, sizeof(g_settings.assist_model), "qwen4:35b");
    snprintf(g_settings.assist_url, sizeof(g_settings.assist_url), "http://localhost:8080/v1");
    snprintf(g_settings.assist_key, sizeof(g_settings.assist_key), "sk-secret-123");
    CHECK(settings_save("settings.ini"), "save");
    CHECK(file_has("settings.ini", "assist_model=qwen4:35b") && file_has("settings.ini", "assist_url=http://localhost:8080/v1"),
          "text rows in the ini");
    CHECK(!file_has("settings.ini", "sk-secret-123") && !file_has("settings.ini", "assist_key"), "no key in the ini");
    struct stat st;
    CHECK(stat("assistant.key", &st) == 0 && (st.st_mode & 0777) == 0600, "assistant.key is 0600");
    CHECK(file_has("assistant.key", "sk-secret-123"), "key in assistant.key");

    settings_reset();
    CHECK(!g_settings.assist_model[0] && !g_settings.assist_key[0], "reset empties text rows");
    CHECK(settings_load("settings.ini"), "load");
    CHECK(g_settings.assist_provider == AP_LOCAL && !strcmp(g_settings.assist_model, "qwen4:35b") &&
          !strcmp(g_settings.assist_url, "http://localhost:8080/v1") && !strcmp(g_settings.assist_key, "sk-secret-123"),
          "round trip: %d %s %s", g_settings.assist_provider, g_settings.assist_model, g_settings.assist_key);

    // layout_defaults: Explorer a sinistra, assistente a destra, quattro dimensioni; il lato torna dall'ini
    settings_reset();
    CHECK(g_settings.explorer_side == DOCK_LEFT && g_settings.chat_side == DOCK_RIGHT, "layout sides %d %d",
          g_settings.explorer_side, g_settings.chat_side);
    CHECK(g_settings.side_size[DOCK_LEFT] == 264 && g_settings.side_size[DOCK_RIGHT] == 400 &&
          g_settings.side_size[DOCK_TOP] == 200 && g_settings.side_size[DOCK_BOTTOM] == 200, "side sizes");
    g_settings.chat_side = DOCK_BOTTOM;
    for (int i = 0; i < settings_count(); i++) {   // le misure vanno a passi di 10 px, le porte di 1
        const char* k = settings_get(i)->key;
        if (!strcmp(k, "side_left") || !strcmp(k, "server_mysql_port")) settings_step(i, 1);
    }
    CHECK(g_settings.side_size[DOCK_LEFT] == 274 && g_settings.server_mysql_port == 3307, "int steps %d %d",
          g_settings.side_size[DOCK_LEFT], g_settings.server_mysql_port);
    g_settings.side_size[DOCK_BOTTOM] = 333;
    CHECK(settings_save("settings.ini") && file_has("settings.ini", "side_bottom=333"), "layout in the ini");
    settings_reset();
    CHECK(settings_load("settings.ini") && g_settings.chat_side == DOCK_BOTTOM && g_settings.side_size[DOCK_BOTTOM] == 333,
          "layout round trip %d %d", g_settings.chat_side, g_settings.side_size[DOCK_BOTTOM]);
    FILE* bad = fopen("bad.ini", "w");
    if (bad) { fputs("[Layout]\nchat_side=Nowhere\n", bad); fclose(bad); }
    settings_reset();
    settings_load("bad.ini");
    CHECK(g_settings.chat_side == DOCK_RIGHT, "unknown side keeps the default %d", g_settings.chat_side);
    settings_load("settings.ini");

    // minimappa: spenta in partenza, resta accesa dopo salva e ricarica
    CHECK(!g_settings.minimap, "minimap off by default");
    g_settings.minimap = 1;
    CHECK(settings_save("settings.ini"), "save minimap");
    settings_reset();
    CHECK(settings_load("settings.ini") && g_settings.minimap, "minimap round trip");
    g_settings.assist_key[0] = '\0';
    CHECK(settings_save("settings.ini") && stat("assistant.key", &st) != 0, "empty key removes assistant.key");
    return test_summary("settings");
}
