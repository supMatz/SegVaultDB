#include "sql_explain.h"
#include "i18n.h"
#include <string.h>

// Il primo frammento contenuto nel messaggio vince: i più specifici vanno prima.
// Con also != NULL servono entrambi i frammenti.
static const struct { const char* frag; const char* also; const char* text; } HINTS[] = {
    { "Unterminated string literal", NULL, "A quote was opened and never closed. Add the missing ' or \" at the end of the text." },
    { "Unexpected token", NULL, "Something is out of place or a word is misspelled. Look just before the marked point: often a missing comma or parenthesis." },
    { "Expected ", NULL, "The statement stops or continues in a way SQL does not allow. Check the marked point for a missing word, comma or parenthesis." },
    { "atabase", "not found", "No database has this name. Check the spelling, or create it with CREATE DATABASE." },
    { "already exists", NULL, "Something with this name already exists. Pick another name, or use IF NOT EXISTS." },
    { "Table", "not found", "There is no table or view with this name in the current database. Check the spelling and the selected database (USE name)." },
    { "Unknown column", NULL, "The table has no column with this name. Check the spelling, or open the table structure to see its columns." },
    { "is ambiguous", NULL, "Two of the joined tables have a column with this name. Write table.column to say which one you mean." },
    { "Duplicate entry", NULL, "Another row already has this value, and the column must be unique. Use a different value, or update the existing row." },
    { "cannot be NULL", NULL, "This column needs a value. Give it one in the INSERT or UPDATE, or set a DEFAULT on the column." },
    { "Foreign key", NULL, "The row points to a row of another table that does not exist (or is still referenced). Insert that row first, or fix the value." },
    { "CHECK constraint", NULL, "The value breaks a rule set on the table. Look at the rule in the message and change the value." },
    { "Value too long", NULL, "The text is longer than the column allows. Shorten it, or make the column wider with ALTER TABLE." },
    { "out of range for column", NULL, "The number does not fit in the column type. Use a smaller value, or a larger type such as BIGINT or DECIMAL." },
    { "Column count doesn't match", NULL, "The number of values is different from the number of columns. Count both lists and make them equal." },
    { "more than one row", NULL, "A subquery used as a single value returned several rows. Add a WHERE, a LIMIT 1, or use IN instead of =." },
    { "Unknown function", NULL, "No function has this name. Check the spelling, or create it with CREATE FUNCTION." },
    { "Function '", "' not found", "No function has this name. Check the spelling, or create it with CREATE FUNCTION." },
};

const char* sql_error_explain(const char* err) {
    if (!err) return NULL;
    for (size_t i = 0; i < sizeof HINTS / sizeof *HINTS; i++)
        if (strstr(err, HINTS[i].frag) && (!HINTS[i].also || strstr(err, HINTS[i].also))) return tr(HINTS[i].text);
    return NULL;
}
