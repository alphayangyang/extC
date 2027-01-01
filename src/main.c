#include "driver.h"
#include "forge_facts.h"
#include "forge_worker.h"
#include <string.h>
#ifdef _WIN32
#include <stdlib.h>
#include <windows.h>
#include <shellapi.h>
#include "win_args.h"
#include <locale.h>
static int driver(int argc, char **argv);
EXTC_WINDOWS_MAIN(driver)
/** @brief Use the UTF-8 character locale for the Windows argument vector before entering the
 * shared driver. */
static int driver(int argc, char **argv) {
    setlocale(LC_CTYPE, ".UTF8");
#else
/** @brief Return the shared driver's exit status to the host. */
int main(int argc, char **argv) {
#endif
    if (argc == 2 && !strcmp(argv[1], "--forge-worker")) return forgeWorker();
    if (argc >= 2 && !strcmp(argv[1], "--forge-facts")) return forgeFacts(argc, argv);
    return extcDriver(argc, argv);
}
