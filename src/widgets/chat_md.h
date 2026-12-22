#ifndef SV_CHAT_MD_H
#define SV_CHAT_MD_H
#include "../platform/platform.h"
#include <stdbool.h>

// disegna (draw=true) o misura soltanto il testo t largo w; ritorna l'altezza, uguale nei due casi
int chat_md(PlatformWindow* win, const char* t, int x, int y, int w, Color fg, bool draw);

#endif
