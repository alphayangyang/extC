#ifndef EXTC_MIR_CONSOLE_IMPORT_H
#define EXTC_MIR_CONSOLE_IMPORT_H

/* Only the standard provider owns these names. Keep other C imports intact. */
static inline bool mcConsoleImport(const MirBoundary *c) {
    return c && !c->body && !c->exported && c->library && c->symbol &&
           !strcmp(c->library, "extc-runtime") &&
           (!strcmp(c->symbol, "extc_cout_put") || !strcmp(c->symbol, "extc_cout_flush") ||
            !strcmp(c->symbol, "extc_cout_f64") || !strcmp(c->symbol, "extc_format_f64"));
}
#endif
