// Glazeline's version: the one place it is written. main.cpp (the About box) and
// res/glazeline.rc (the exe's version resource) read it, and the release workflow checks the
// tag against it. Plain #defines only: rc.exe reads this file too.
#pragma once

#define GLAZELINE_VERSION_MAJOR 0
#define GLAZELINE_VERSION_MINOR 2
#define GLAZELINE_VERSION_PATCH 0

// "0.2.0", built from the numbers above.
#define GLAZELINE_VERSION_STR2(x) #x
#define GLAZELINE_VERSION_STR1(x) GLAZELINE_VERSION_STR2(x)
#define GLAZELINE_VERSION_STRING                    \
    GLAZELINE_VERSION_STR1(GLAZELINE_VERSION_MAJOR) "." \
    GLAZELINE_VERSION_STR1(GLAZELINE_VERSION_MINOR) "." \
    GLAZELINE_VERSION_STR1(GLAZELINE_VERSION_PATCH)
