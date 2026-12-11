// Compiles the minih264 H.264 encoder (single-header, public domain / CC0).
// Kept in its own C translation unit: minih264 and minimp4 share internal
// names, and the library is C (implicit void* conversions) rather than C++.
#if defined(__clang__)
// On Emscripten and Windows minih264 deliberately sets its own byte-order
// macros after the system headers have defined them.
#pragma clang diagnostic ignored "-Wmacro-redefined"
#endif
#define MINIH264_IMPLEMENTATION
#include "minih264e.h"
