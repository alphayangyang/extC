#ifndef EXTC_DRIVER_H
#define EXTC_DRIVER_H
#include "base.h"
#include <stdio.h>

/** @brief Process a compiler invocation and return its process exit status. */
int extcDriver(int argc, char **argv);
/** @brief Locate the program in a directory, reporting invalid entries and ambiguous choices. */
const char *findProjectEntry(Arena *a, const char *dir);
/** @brief Print the build version, including a local revision for the development entry point. */
void driverPrintVersion(FILE *out, const char *argv0);
/** @brief Print command-line help for this build profile. */
void usage(const char *argv0);
/** @brief Read an option value from the current or following argument. */
const char *optValue(const char *arg, const char *name, int *i, int argc, char **argv);
/** @brief Run a command and append captured output to the supplied buffer. */
int driverCapture(char *const argv[], Buf *out);
/** @brief Append the compiler and linker flags for one package. */
bool appendPkgConfig(Arena *a, Vec *args, const char *name);
/** @brief Collect required native libraries and packages from loaded modules. */
bool loadModuleLinks(Arena *a, Vec *ctxs, Vec *args, Vec *libNames, Vec *pkgNames, const char *host);
#endif
