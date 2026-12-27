#ifndef EXTC_MIR_REPORT_H
#define EXTC_MIR_REPORT_H
#include "analysis.h"
#include <stdio.h>

/** @brief Report resolved storage plans for native bodies and the reasons any plans are
 * blocked. */
void mirPrintMemory(FILE *out, MirAnalyses *a);
/** @brief Validate lifetimes and construct the report using a separate model of GC boundaries. */
bool mirPrintGcPlan(FILE *out, MirAnalyses *a, const char *incomplete);
/** @brief Render module and function analysis results to the supplied stream. */
void mirPrintReport(FILE *out, MirAnalyses *a);
#endif
