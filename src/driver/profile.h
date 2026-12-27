#ifndef EXTC_DRIVER_PROFILE_H
#define EXTC_DRIVER_PROFILE_H
#ifndef EXTC_WITH_LEGACY
#define EXTC_WITH_LEGACY 1
#endif
#ifndef EXTC_WITH_MIR
#define EXTC_WITH_MIR 1
#endif
#if !EXTC_WITH_MIR && !EXTC_WITH_LEGACY
#error "At least one compiler backend is required"
#endif
#endif
