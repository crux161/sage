/*
 * Single translation unit compiling the vendored miniaudio library.
 * Configuration macros (such as MA_NO_DEVICE_IO, MA_NO_RUNTIME_LINKING,
 * and MA_NO_THREADING for KUMO/NIMBUS) are propagated as PUBLIC compile
 * definitions on the CMake `miniaudio` target so callers including
 * <miniaudio.h> always observe matching struct layouts.
 */
#if defined(__kumo__)
#ifndef MA_NO_DEVICE_IO
#define MA_NO_DEVICE_IO
#endif
#ifndef MA_NO_RUNTIME_LINKING
#define MA_NO_RUNTIME_LINKING
#endif
#ifndef MA_NO_THREADING
#define MA_NO_THREADING
#endif
#endif

#define MINIAUDIO_IMPLEMENTATION
#include "miniaudio.h"
