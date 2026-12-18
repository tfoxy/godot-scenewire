#pragma once

// CMake sets this on the shared library. Standalone tests of individual
// translation units use the default diagnostics-enabled behavior.
#ifndef SCENEWIRE_DEV_PATHS
#define SCENEWIRE_DEV_PATHS 1
#endif

// A test-only fault or sabotage switch, read from the raw environment. Release builds
// (SCENEWIRE_DEV_PATHS off) drop the read and the name with it: the switch is always unset there,
// and no release library carries a knob whose only job is to inject faults.
#if SCENEWIRE_DEV_PATHS
#define GRC_TEST_SWITCH(name) (::grc::rs::env(name))  // declared in rs_platform.h
#else
#define GRC_TEST_SWITCH(name) (static_cast<const char *>(nullptr))
#endif
