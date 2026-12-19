// Generated from sdk/abi/client_abi.rs by `plusmc-mod sync-headers`.
// Do not edit by hand.
#ifndef PLUSMC_GENERATED_CLIENT_ABI_H
#define PLUSMC_GENERATED_CLIENT_ABI_H

#include <stdint.h>

#if defined(_WIN32)
#define PMC_CLIENT_EXPORT __declspec(dllexport)
#elif defined(__GNUC__) || defined(__clang__)
#define PMC_CLIENT_EXPORT __attribute__((visibility("default")))
#else
#define PMC_CLIENT_EXPORT
#endif

#define PMC_CLIENT_ABI_VERSION 1u
#define PMC_CLIENT_MANIFEST_API 1u
#define PMC_CLIENT_LOG_DEBUG 0u
#define PMC_CLIENT_LOG_INFO 1u
#define PMC_CLIENT_LOG_WARN 2u
#define PMC_CLIENT_LOG_ERROR 3u
#define PMC_CLIENT_EVENT_TICK 1u
#define PMC_CLIENT_EVENT_WORLD_FRAME 2u
#define PMC_CLIENT_EVENT_MENU_FRAME 3u
#define PMC_CLIENT_EVENT_SERVER_JOIN 4u
#define PMC_CLIENT_EVENT_SERVER_LEAVE 5u

typedef struct pmc_client_frame pmc_client_frame;
typedef struct pmc_client_event pmc_client_event;
typedef struct pmc_client_api pmc_client_api;
typedef struct pmc_client_module pmc_client_module;

typedef void (*pmc_client_event_fn)(void*, pmc_client_event*);
typedef void (*pmc_client_task_fn)(void*);
typedef void (*pmc_client_log_fn)(void*, int32_t, const char*);
typedef int32_t (*pmc_client_on_fn)(void*, uint32_t, pmc_client_event_fn, void*);
typedef uint64_t (*pmc_client_schedule_fn)(void*, uint32_t, uint32_t, pmc_client_task_fn, void*);
typedef int32_t (*pmc_client_cancel_fn)(void*, uint64_t);
typedef uint64_t (*pmc_client_tick_count_fn)(void*);
typedef const char* (*pmc_client_version_fn)(void*);
typedef int32_t (*pmc_client_frame_size_fn)(pmc_client_frame*);
typedef void (*pmc_client_frame_rect_fn)(pmc_client_frame*, int32_t, int32_t, int32_t, int32_t,
                                         uint32_t);
typedef void (*pmc_client_frame_text_fn)(pmc_client_frame*, int32_t, int32_t, const char*,
                                         uint32_t);
typedef int32_t (*pmc_client_load_fn)(const pmc_client_api*, void**);
typedef void (*pmc_client_lifecycle_fn)(void*);

struct pmc_client_event {
  uint32_t struct_size;
  uint32_t event_type;
  uint64_t tick;
  const char* player;
  pmc_client_frame* frame;
};

struct pmc_client_api {
  uint32_t struct_size;
  uint32_t abi_version;
  void* host;
  pmc_client_log_fn log;
  pmc_client_on_fn on;
  pmc_client_schedule_fn schedule;
  pmc_client_cancel_fn cancel;
  pmc_client_tick_count_fn tick_count;
  pmc_client_version_fn client_version;
  pmc_client_frame_size_fn frame_width;
  pmc_client_frame_size_fn frame_height;
  pmc_client_frame_rect_fn frame_rect;
  pmc_client_frame_text_fn frame_text;
};

struct pmc_client_module {
  uint32_t struct_size;
  uint32_t abi_version;
  const char* name;
  const char* version;
  pmc_client_load_fn on_load;
  pmc_client_lifecycle_fn on_enable;
  pmc_client_lifecycle_fn on_disable;
  pmc_client_lifecycle_fn on_unload;
};

#ifdef __cplusplus
extern "C" {
#endif
PMC_CLIENT_EXPORT const pmc_client_module* pmc_client_mod_entry(void);
#ifdef __cplusplus
}
#endif

#endif
