// See provider.c.
#pragma once
// The project builds with -fvisibility=hidden; the test DSOs must export these so the importer's GOT references them and
// dlsym can reach them.
#define GOT_EXPORT __attribute__((visibility("default")))
#ifdef __cplusplus
extern "C" {
#endif
GOT_EXPORT int got_provider_fn(int x);
GOT_EXPORT int got_provider_fn2(int x);
GOT_EXPORT int got_provider_replacement(int x);
#ifdef __cplusplus
}
#endif
