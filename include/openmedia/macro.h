#pragma once

#if defined(_WIN32)
#define OPENMEDIA_DLL_EXPORT __declspec(dllexport)
#define OPENMEDIA_DLL_IMPORT __declspec(dllimport)
#else
#define OPENMEDIA_DLL_EXPORT __attribute__((visibility("default")))
#define OPENMEDIA_DLL_IMPORT __attribute__((visibility("default")))
#endif

#if defined(OPENMEDIA_DYNAMIC_IMPORT)
#define OPENMEDIA_ABI OPENMEDIA_DLL_IMPORT
#elif defined(OPENMEDIA_DYNAMIC)
#define OPENMEDIA_ABI OPENMEDIA_DLL_EXPORT
#else
#define OPENMEDIA_ABI
#endif

// The enumerators take `type` as well where the language can say so. Without it MSVC makes every
// enum `int`, which turns a four-CC above 0x7FFFFFFF (OM_CODEC_PNG) negative and out of a switch.
#if defined(__cplusplus) || (defined(__STDC_VERSION__) && __STDC_VERSION__ >= 202311L)
#define OM_ENUM(name, type) \
  typedef type name;        \
  enum name##_ : type
#else
#define OM_ENUM(name, type) \
  typedef type name;        \
  enum name##_
#endif
