#ifndef FOLDER_PICK_H
#define FOLDER_PICK_H
#include "line_edit.h"
#include "platform.h"

// pulsante "Browse…" accanto a un campo cartella: finestra di scelta del sistema (Linux: zenity / kdialog in un
// thread, l'interfaccia continua a ridisegnarsi; Windows: modale). Una sola alla volta.
// Parte dal testo del campo ("~" = home). false se ce n'è già una aperta.
bool folder_pick_start(PlatformWindow* win, LineEdit* le, const char* title);
// a ogni giro, per il campo le: 1 = scelta scritta nel campo, -1 = nessuna finestra nel sistema (si scrive a mano),
// 0 = niente (ancora aperta, annullata o per un altro campo)
int  folder_pick_poll(LineEdit* le);

#endif
