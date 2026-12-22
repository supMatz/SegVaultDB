/*
SCOPO: astrarre Win32 e Xlib in un'unica interfaccia.
       tutto il codice dei widget usa SOLO questo header.
       non include mai <windows.h> o <X11/Xlib.h> direttamente.

       Tutte le stringhe passate alle funzioni di testo sono UTF-8.
*/

#ifndef PLATFORM_H
#define PLATFORM_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

// tipi geometrici (point, rectangle [x offset from left, y offset from top, h altezza, w larghezza], color)
typedef struct { int x, y; } Point;
typedef struct { int x, y, w, h; } Rect;
typedef struct { uint8_t r, g, b, a; } Color;

// palette di base (vedi anche widgets/theme.h per la palette completa)
#define COLOR_BG        (Color){13,  15,  20,  255}  // blu notte profondo
#define COLOR_PANEL     (Color){19,  22,  30,  255}  // pannelli blu scuro
#define COLOR_ACCENT    (Color){124, 106, 255, 255}  // viola elettrico
#define COLOR_TEXT      (Color){226, 230, 242, 255}  // bianco freddo
#define COLOR_TEXT_DIM  (Color){104, 112, 140, 255}  // grigio blu
#define COLOR_BORDER    (Color){36,  41,  56,  255}  // bordi appena visibili
#define COLOR_HOVER     (Color){30,  34,  47,  255}  // hover
#define COLOR_SELECT    (Color){52,  44,  120, 255}  // selezione viola

#define SV_MOD_CTRL  0x01
#define SV_MOD_SHIFT 0x02
#define SV_MOD_ALT   0x04

// pulsanti del mouse (evt->mouse_button)
#define SV_MOUSE_LEFT   1
#define SV_MOUSE_MIDDLE 2
#define SV_MOUSE_RIGHT  3

// platform.h — visibile a tutti
typedef struct PlatformWindow PlatformWindow;  // forward declaration, esiste ma non sai cosa contiene

// definizione tipi di evento nelle finestre
typedef enum {
    EVT_NONE,
    EVT_QUIT,          // uscita dall'app da parte dell'utente
    EVT_MOUSE_MOVE,    // movimento mouse
    EVT_MOUSE_UP,      // rilascio pulsante mouse
    EVT_MOUSE_DOWN,    // pressione pulsante mouse
    EVT_KEY_DOWN,      // pressione tasto (tasti speciali o scorciatoie Ctrl+lettera)
    EVT_KEY_UP,        // rilascio tasto
    EVT_CHAR,          // inserimento testo (evt->character = codepoint unicode)
    EVT_RESIZE,        // ridimensionamento finestra
    EVT_PAINT,         // stampa a schermo della finestra
    EVT_MOUSE_WHEEL,   // rotella: evt->wheel_delta > 0 su, < 0 giù
    EVT_TRAY_OPEN,     // icona nell'area di notifica: mostra la finestra
    EVT_TRAY_DASHBOARD,// menu dell'icona: apri il cruscotto nel browser
    EVT_TRAY_TOGGLE,   // menu dell'icona: avvia / ferma il server
    EVT_TRAY_QUIT,     // menu dell'icona: esci davvero
} sEventType;

// codici tasti speciali generalizzati
typedef enum {
    KEY_NONE,
    KEY_ENTER, KEY_ESCAPE, KEY_BACKSPACE, KEY_DELETE,
    KEY_LEFT,  KEY_RIGHT,  KEY_UP,        KEY_DOWN,
    KEY_TAB,   KEY_HOME,   KEY_END,
    KEY_CTRL,  KEY_SHIFT,
    KEY_F1,    KEY_F2,     KEY_F3,        KEY_F4,     KEY_F5,
    KEY_PAGEUP, KEY_PAGEDOWN,
    KEY_LETTER,   // Ctrl/Alt + lettera o simbolo: il carattere (minuscolo) è in evt->character
} sKeyCode;

typedef struct{
    sEventType type;
    int mouse_x, mouse_y;
    int mouse_button;            // SV_MOUSE_LEFT / MIDDLE / RIGHT
    sKeyCode key;                // tasto premuto se EVT_KEY_DOWN
    uint32_t character;          // unicode se EVT_CHAR (o lettera se key == KEY_LETTER)
    int new_width, new_height;   // nuove dimensioni se EVT_RESIZE
    uint32_t modifiers;          // SV_MOD_CTRL | SV_MOD_SHIFT | SV_MOD_ALT
    int wheel_delta;             // EVT_MOUSE_WHEEL: +1 su, -1 giù
    const char* text;            // EVT_CHAR dal lettore di schermo: tutto il nuovo testo del campo (character = 0), valido fino al prossimo platform_poll_event
} sEvent;

// stili di font disponibili
typedef enum {
    FONT_UI = 0,        // sans-serif per l'interfaccia
    FONT_UI_BOLD,       // sans-serif grassetto (titoli, header)
    FONT_MONO,          // monospace per editor SQL e dati
    FONT_MONO_BOLD,     // monospace grassetto
    FONT_STYLE_COUNT
} FontStyle;

// cursori del mouse
typedef enum {
    CURSOR_ARROW = 0,
    CURSOR_IBEAM,       // testo
    CURSOR_HAND,        // elemento cliccabile
    CURSOR_RESIZE_V,    // splitter orizzontale (trascina su/giù)
    CURSOR_RESIZE_H,    // splitter verticale (trascina sx/dx)
    CURSOR_COUNT
} CursorKind;

// inizializzazione della platform (api).
// connessione al sistema grafico del sistema grafico dell'OS.
bool platform_init(void);

// messaggio d'errore bloccante, utilizzabile anche prima di platform_init (es. avvio fallito)
void platform_error_box(const char* title, const char* message);

// creazione finestra con titolo
// ritorna NULL in caso di errore
PlatformWindow* platform_window_create(const char* title, int w, int h);

// mostra la finestra
void platform_window_show(PlatformWindow* win);

// legge il prossimo evento dalla coda, (non bloccante)
// ritorna false se non ci sono eventi
bool platform_poll_event(PlatformWindow* win, sEvent* evt);

// attende fino a timeout_ms che arrivi un evento (evita il busy-loop al 100% di CPU)
void platform_wait_event(PlatformWindow* win, int timeout_ms);

// millisecondi monotoni (per animazioni, doppio click, blink del cursore)
uint64_t platform_time_ms(void);

//--------------------------------------------------------------------------------------------
// Primitive di disegno -> tutte disegnano nel backbuffer; platform_present(); mostra il frame
//--------------------------------------------------------------------------------------------

// riempimento finestra con un solo colore (pulizia frame)
void platform_clear(PlatformWindow* win, Color c);

// rettangolo pieno (se c.a < 255 il colore viene fuso con lo sfondo dove supportato)
void platform_fill_rect(PlatformWindow* win, Rect r, Color c);

// rettangolo solo bordo
void platform_draw_rect(PlatformWindow* win, Rect r, Color c, int thickness);

// rettangolo con angoli arrotondati
void platform_fill_rect_rounded(PlatformWindow* win, Rect r, Color c, int radius);

// poligono pieno con bordi sfumati (xy: n coppie x, y). Ritorna false se il backend non lo sa fare:
// allora chi chiama lo rasterizza da sé (ui_fill_polygon).
bool platform_fill_polygon(PlatformWindow* win, const float* xy, int n, Color c);

// linea tra due punti
void platform_draw_line(PlatformWindow* win, Point a, Point b, Color c, int thickness);

// limita tutte le operazioni di disegno successive al rettangolo r
void platform_set_clip(PlatformWindow* win, Rect r);
void platform_reset_clip(PlatformWindow* win);

// testo con font di sistema (FONT_UI)
// pos = angolo in alto a sinistra del testo; size = altezza in pixel; ritorna la larghezza del testo disegnato
int  platform_draw_text(PlatformWindow* win, const char* text, Point pos, Color c, int size);

// misura la larghezza di un testo senza disegnarlo (FONT_UI)
int  platform_measure_text(PlatformWindow* win, const char* text, int size);

// versioni estese: scelta dello stile e lunghezza in byte (len < 0 = fino al '\0')
int  platform_draw_text_ex(PlatformWindow* win, const char* text, int len, Point pos, Color c, int size, FontStyle style);
int  platform_measure_text_ex(PlatformWindow* win, const char* text, int len, int size, FontStyle style);

// altezza della riga di testo (ascent + descent) per un font: serve per centrare verticalmente
int  platform_text_height(PlatformWindow* win, int size, FontStyle style);

// disegna un'immagine pw x ph (0xAARRGGBB, alfa non premoltiplicato) scalata in dest, con trasparenza
void platform_draw_bitmap(PlatformWindow* win, Rect dest, const uint32_t* pixels, int pw, int ph);

// legge i pixel già disegnati (non ancora presentati) del rettangolo r del backbuffer:
// out = r.w * r.h valori 0x00RRGGBB, riga per riga; false se non riesce
bool platform_read_pixels(PlatformWindow* win, Rect r, uint32_t* out);

// presenta il frame disegnato (swap backbuffer → schermo)
void platform_present(PlatformWindow* win);

// scala dell'interfaccia: i widget disegnano in pixel logici (96 dpi), la piattaforma moltiplica per la
// scala (testo nitido alla dimensione reale, non un'immagine ingrandita). 0 = automatica (X11: Xft.dpi o
// SV_UI_SCALE; Windows: dpi del monitor, aggiornato con WM_DPICHANGED). Dopo il cambio arriva un EVT_RESIZE
float platform_ui_scale(PlatformWindow* win);

// Accessibilità: i widget dichiarano i loro nodi mentre disegnano; il testo disegnato diventa etichetta da solo.
// Linux li espone ai lettori di schermo via AT-SPI, Windows via UI Automation. I nodi disegnati dentro un albero
// o una tabella ne sono figli finché il widget non lo chiude con A11Y_END (stesso ruolo, nessun nodo aggiunto).
typedef enum { A11Y_LABEL, A11Y_BUTTON, A11Y_TEXT, A11Y_TAB, A11Y_TABLE, A11Y_TREE, A11Y_MENU_ITEM } A11yRole;
#define A11Y_FOCUSED  1
#define A11Y_SELECTED 2
#define A11Y_DISABLED 4
#define A11Y_END      8
void platform_a11y_node(PlatformWindow* win, A11yRole role, const char* name, const char* text, Rect r, int flags);
void  platform_set_ui_scale(PlatformWindow* win, float scale);

// cursore del mouse sulla finestra
void platform_set_cursor(PlatformWindow* win, CursorKind kind);

// appunti di sistema (UTF-8)
void  platform_set_clipboard(PlatformWindow* win, const char* text);
char* platform_get_clipboard(PlatformWindow* win);   // stringa malloc'd (free() del chiamante) o NULL

// apre un indirizzo (https://...) nel browser predefinito; false se non è possibile
bool  platform_open_url(const char* url);
// apre un file di testo esistente (es. php.ini) nell'editor del sistema; false se non c'è o non si può
bool  platform_open_file(const char* path);
// apre una cartella esistente nel gestore dei file (pannello dei siti); false se non c'è o non si può
bool  platform_open_folder(const char* path);

// finestra "Apri" / "Salva con nome" del sistema (Windows: quella di Esplora risorse; Linux: zenity o
// kdialog, come GNOME e KDE). filter: "SQL files|*.sql;*.txt" ("All files" viene aggiunto); initial:
// cartella o file proposto (anche NULL). Ritorna 1 = scelto (percorso in out), 0 = annullato,
// -1 = nessuna finestra disponibile (il chiamante chiede il percorso a mano).
// Linux: non usa X11, si può chiamare da un thread di lavoro; Windows: dal thread della finestra.
// FILE_DIALOG_FOLDER: sceglie una cartella esistente (filter ignorato)
typedef enum { FILE_DIALOG_OPEN, FILE_DIALOG_SAVE, FILE_DIALOG_FOLDER } FileDialogKind;
int   platform_file_dialog(PlatformWindow* win, FileDialogKind kind, const char* title, const char* filter,
                           const char* initial, char* out, size_t outsz);

// icona nell'area di notifica (Windows; X11 con un system tray XEmbed: KDE, XFCE, Cinnamon, MATE, ...).
// false se non c'è un'area di notifica. Clic: EVT_TRAY_OPEN; menu (Windows): gli altri EVT_TRAY_*
bool  platform_tray_enable(PlatformWindow* win, const char* tooltip);
void  platform_tray_update(PlatformWindow* win, const char* tooltip, bool active);   // verde = attivo
void  platform_tray_disable(PlatformWindow* win);
// finestra nascosta (resta solo l'icona) o di nuovo visibile e in primo piano
void  platform_window_set_visible(PlatformWindow* win, bool visible);
bool  platform_window_visible(PlatformWindow* win);
// una sola finestra per cartella dei dati (B1): la prima ascolta (Linux: socket <dati>/gui.sock; Windows: la classe
// della finestra), il secondo avvio chiede di mostrarla (EVT_TRAY_OPEN nella prima) ed esce. activate: true se c'era
void  platform_instance_listen(PlatformWindow* win, const char* data_dir);
bool  platform_instance_activate(const char* data_dir);

// avvio con il computer (all'accesso dell'utente): command è la riga di comando completa
// (Windows: chiave Run dell'utente; Linux: ~/.config/autostart/segvault.desktop). on=false lo toglie
bool  platform_autostart_set(bool on, const char* command);
bool  platform_autostart_get(void);

// thread di lavoro (usato per eseguire le query senza bloccare l'interfaccia)
typedef struct PlatformThread PlatformThread;
PlatformThread* platform_thread_start(void (*fn)(void* arg), void* arg);  // NULL se non riesce
void            platform_thread_join(PlatformThread* t);                 // attende la fine e libera

// cleanup finale
void platform_window_destroy(PlatformWindow* win);
void platform_shutdown(void);

#endif
