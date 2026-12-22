#include "sample_db.h"

// stesso .incbin dei font (fonts_embed.c): il file entra nell'oggetto, seguito da un byte 0
#ifdef _WIN32
  #define SV_RODATA ".section .rdata,\"dr\"\n"
#else
  #define SV_RODATA ".section .rodata\n"
#endif
#define SV_INCBIN(sym, file) \
    __asm__(SV_RODATA ".global " #sym "\n.balign 16\n" #sym ":\n.incbin \"" file "\"\n" \
            ".global " #sym "_end\n" #sym "_end:\n.byte 0\n.text\n");

SV_INCBIN(sv_sample_uni, "examples/01_universita.sql")
SV_INCBIN(sv_sample_shop, "examples/06_negozio.sql")
SV_INCBIN(sv_sample_rental, "examples/07_noleggio.sql")

extern const char sv_sample_uni[], sv_sample_shop[], sv_sample_rental[];

const char* sample_db_sql(int i) {
    switch (i) {
        case 0:  return sv_sample_uni;
        case 1:  return sv_sample_shop;
        case 2:  return sv_sample_rental;
        default: return 0;
    }
}
