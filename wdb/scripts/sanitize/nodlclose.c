/* LD_PRELOAD shim for sanitizer runs (docs/SANITIZE.md): dlclose() becomes a no-op, so the Vulkan loader's dlclose of the
 * layer and of the ICD at vkDestroyInstance does not unmap them before LeakSanitizer's exit-time check. Without it every
 * leak whose allocation stack passes through an unloaded module is printed with "<unknown module>" frames, and the classifier
 * cannot tell a layer frame from a driver frame. Never shipped; preloaded after the sanitizer runtime:
 *   cc -shared -fPIC -O2 -o nodlclose.so nodlclose.c
 *   LD_PRELOAD=<libasan.so>:<nodlclose.so> ... */
int dlclose(void *handle);
int dlclose(void *handle) {
    (void)handle;
    return 0;
}
