/*
SCOPO: comandi alla GUI da un file (SEGVAULT_UI_SCRIPT=cartella), per svilupparla e provarla senza schermo: vedi
       ui_script.c. Senza la variabile non fa niente.
*/
#ifndef SV_UI_SCRIPT_H
#define SV_UI_SCRIPT_H

#include <stdbool.h>
#include "window.h"


// esegue i comandi in attesa, se ci sono; true = qualcosa è cambiato (ridisegnare). *quit = chiesta l'uscita
bool ui_script_poll(AppWindow* app, PlatformWindow* win, bool* quit);

#endif
