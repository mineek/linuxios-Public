#include <dlfcn.h>
#include <pthread.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include "debug.h"
#include "kernel/calls.h"
#include "kernel/errno.h"
#include "kernel/task.h"
#include "gpu/gpu.h"
#include "gpu/layers.h"
#include "native/native_mem.h"
#include "native/pack_format.h"

#define LOST ((uint64_t) (int64_t) -4)     // VK_ERROR_DEVICE_LOST

static inline float as_float(uint64_t v) { uint32_t w = (uint32_t) v; float f; memcpy(&f, &w, 4); return f; }
static void objects_add(void *handles, uint32_t count, uint64_t parent, int destroy);
static void objects_remove(uint64_t handle);
#include "gpu/vk_calls.inc"

// ---- what a process owns -----------------------------------------------------

// A guest process can die at any moment, but the driver lives on in the app.
struct object {
    uint64_t handle, parent;
    uint64_t size, mapped;                 // VkDeviceMemory: bytes, address in use
    uint32_t order, destroy;
};
struct process {
    struct process *next;
    struct mem *mem;
    pthread_mutex_t lock;
    struct object *v; uint32_t n, cap;     // open addressing, cap a power of 2
    uint32_t order;
    bool broken;                           // crashed inside the driver: its locks may be held
};
static struct process *processes;
static pthread_mutex_t processes_lock = PTHREAD_MUTEX_INITIALIZER;
static __thread struct process *here;

static struct process *process_of(struct mem *mem, bool make) {
    pthread_mutex_lock(&processes_lock);
    struct process *p = processes;
    while (p && p->mem != mem) p = p->next;
    if (!p && make && (p = calloc(1, sizeof *p))) {
        p->mem = mem;
        pthread_mutex_init(&p->lock, NULL);
        p->next = processes; processes = p;
    }
    pthread_mutex_unlock(&processes_lock);
    return p;
}

static uint32_t hash(uint64_t h) { return (uint32_t) ((h * 0x9e3779b97f4a7c15ull) >> 32); }
static struct object *find(struct process *p, uint64_t handle) {
    if (!p->cap) return NULL;
    for (uint32_t i = hash(handle) & (p->cap - 1); p->v[i].handle; i = (i + 1) & (p->cap - 1))
        if (p->v[i].handle == handle) return &p->v[i];
    return NULL;
}
static void insert(struct process *p, struct object o) {
    uint32_t i = hash(o.handle) & (p->cap - 1);
    while (p->v[i].handle && p->v[i].handle != o.handle) i = (i + 1) & (p->cap - 1);
    if (!p->v[i].handle) p->n++;
    p->v[i] = o;
}
static void objects_add(void *handles, uint32_t count, uint64_t parent, int destroy) {
    struct process *p = here;
    pthread_mutex_lock(&p->lock);
    for (uint32_t k = 0; k < count; k++) {
        uint64_t h = ((uint64_t *) handles)[k];
        if (!h) continue;
        if (p->n * 2 >= p->cap) {
            struct object *old = p->v; uint32_t cap = p->cap;
            struct object *v = calloc(cap ? cap * 2 : 256, sizeof *v);
            if (!v) break;                 // only means a leak later
            p->v = v; p->cap = cap ? cap * 2 : 256; p->n = 0;
            for (uint32_t i = 0; i < cap; i++) if (old[i].handle) insert(p, old[i]);
            free(old);
        }
        insert(p, (struct object) {.handle = h, .parent = parent, .order = p->order++, .destroy = destroy});
    }
    pthread_mutex_unlock(&p->lock);
}
static void remove_locked(struct process *p, struct object *o) {
    const uint32_t mask = p->cap - 1;
    uint32_t hole = o - p->v;
    p->n--;
    for (uint32_t i = (hole + 1) & mask; p->v[i].handle; i = (i + 1) & mask) {
        uint32_t home = hash(p->v[i].handle) & mask;
        if (((i - home) & mask) >= ((i - hole) & mask)) { p->v[hole] = p->v[i]; hole = i; }
    }
    p->v[hole].handle = 0;
}
static void objects_remove(uint64_t handle) {
    struct process *p = here;
    if (!handle) return;
    pthread_mutex_lock(&p->lock);
    struct object *o = find(p, handle);
    if (o) remove_locked(p, o);
    pthread_mutex_unlock(&p->lock);
}

static int newest_first(const void *a, const void *b) {
    uint32_t x = ((const struct object *) a)->order, y = ((const struct object *) b)->order;
    return x < y ? 1 : x > y ? -1 : 0;
}
static uint64_t on_big_stack(uint64_t (*f)(const uint64_t *), const uint64_t *a);

static uint64_t clean_up(const uint64_t *a) {
    struct process *p = (void *) (uintptr_t) a[0];
    struct object *v = malloc((p->n + 1) * sizeof *v);
    if (!v) return 0;
    uint32_t n = 0;
    for (uint32_t i = 0; i < p->cap; i++) if (p->v[i].handle) v[n++] = p->v[i];
    qsort(v, n, sizeof *v, newest_first);
    for (uint32_t i = 0; i < n; i++)
        if (v[i].destroy == VK_DestroyDevice) vk_calls[VK_DeviceWaitIdle](&v[i].handle);
    for (uint32_t i = 0; i < n; i++) {
        bool top = v[i].destroy == VK_DestroyDevice || v[i].destroy == VK_DestroyInstance;
        uint64_t args[3] = {top ? v[i].handle : v[i].parent, top ? 0 : v[i].handle, 0};
        vk_calls[v[i].destroy](args);
    }
    free(v);
    return n;
}

void gpu_process_gone(struct mem *mem) {
    if (!processes) return;
    pthread_mutex_lock(&processes_lock);
    struct process **at = &processes, *p;
    while (*at && (*at)->mem != mem) at = &(*at)->next;
    if ((p = *at)) *at = p->next;
    pthread_mutex_unlock(&processes_lock);
    if (!p) return;
    layers_process_gone(mem);
    if (p->n && !p->broken) {
        here = p;
        uint64_t a[1] = {(uintptr_t) p};
        uint64_t n = on_big_stack(clean_up, a);
        printk("GPU: freed %llu objects of a process that ended\n", (unsigned long long) n);
    }
    here = NULL;                           // exec: this thread goes on with other memory
    pthread_mutex_destroy(&p->lock);
    free(p->v); free(p);
}

// ---- the driver ----------------------------------------------------------------

static char driver_path[1024];
static uint8_t available[VK_CALLS];
void *objc_autoreleasePoolPush(void);
void objc_autoreleasePoolPop(void *);

void gpu_init(const char *driver) { if (driver) snprintf(driver_path, sizeof driver_path, "%s", driver); }

struct instance_info { uint32_t type; const void *next; uint32_t flags; const void *app; uint32_t nlayers; const char *const *layers;
    uint32_t nextensions; const char *const *extensions; };
struct app_info { uint32_t type; const void *next; const char *app; uint32_t app_version; const char *engine; uint32_t engine_version, api; };
struct extension { char name[256]; uint32_t version; };

static atomic_bool paused;
static void (*_Atomic pause_driver)(bool);
void gpu_pause(bool pause) {
    atomic_store(&paused, pause);
    void (*f)(bool) = atomic_load(&pause_driver);
    if (f) f(pause);
}
bool gpu_paused(void) { return atomic_load(&paused); }

static bool load_driver(void) {
    if (!driver_path[0]) return false;
    void *lib = dlopen(driver_path, RTLD_NOW | RTLD_LOCAL);
    if (!lib) { printk("GPU: %s\n", dlerror()); return false; }
    void *(*get)(void *, const char *) = dlsym(lib, "vk_icdGetInstanceProcAddr");
    if (!get) return false;
    // This instance, with everything enabled, is only for looking up functions.
    int (*enumerate)(const char *, uint32_t *, struct extension *) = get(NULL, "vkEnumerateInstanceExtensionProperties");
    int (*create)(const struct instance_info *, const void *, void **) = get(NULL, "vkCreateInstance");
    if (!enumerate || !create) return false;
    static struct extension ext[128];
    const char *names[128];
    uint32_t n = 128;
    if (enumerate(NULL, &n, ext) < 0) return false;
    for (uint32_t i = 0; i < n; i++) names[i] = ext[i].name;
    struct app_info app = {.type = 0, .app = "linuxios", .api = 1u << 22 | 4u << 12};
    struct instance_info info = {.type = 1, .app = &app, .nextensions = n, .extensions = names};
    void *instance = NULL;
    int r = create(&info, NULL, &instance);
    if (r < 0) { printk("GPU: no instance (%d)\n", r); return false; }
    int (*devices)(void *, uint32_t *, void **) = get(instance, "vkEnumeratePhysicalDevices");
    uint32_t count = 0;
    if (!devices || devices(instance, &count, NULL) < 0 || !count) { printk("GPU: the driver does not support this device\n"); return false; }
    unsigned have = 0;
    for (int i = 0; i < VK_CALLS; i++) {
        for (const char *name = vk_names[i]; *name && !vk_functions[i]; name += strlen(name) + 1) {
            vk_functions[i] = get(instance, name);
            if (!vk_functions[i]) vk_functions[i] = get(NULL, name);
        }
        available[i] = vk_functions[i] != NULL;
        have += available[i];
    }
    layers_init(&(struct layer_driver) {.texture = dlsym(lib, "kk_linuxios_texture"), .signal = dlsym(lib, "kk_linuxios_signal"),
        .wait = vk_functions[VK_WaitForFences], .reset = vk_functions[VK_ResetFences]});
    atomic_store(&pause_driver, (void (*)(bool)) dlsym(lib, "kk_linuxios_pause"));
    if (gpu_paused()) gpu_pause(true);
    printk("GPU: %u of %u Vulkan commands\n", have, VK_CALLS);
    return true;
}
static bool driver_ok;
static void load_driver_once(void) { void *pool = objc_autoreleasePoolPush(); driver_ok = load_driver(); objc_autoreleasePoolPop(pool); }

// ---- calls -----------------------------------------------------------------------

// Compiling shaders takes more stack than a guest thread's host thread has.
#define STACK (4ul << 20)
uint64_t gpu_on_stack(uint64_t (*f)(const uint64_t *), const uint64_t *a, void *stack_end);
static __thread char *stack;
static pthread_key_t stack_key;
static pthread_once_t stack_once = PTHREAD_ONCE_INIT;
static void free_stack(void *p) { munmap(p, STACK); }
static void stack_key_init(void) { pthread_key_create(&stack_key, free_stack); }
static uint64_t on_big_stack(uint64_t (*f)(const uint64_t *), const uint64_t *a) {
    if (!stack) {
        pthread_once(&stack_once, stack_key_init);
        char *p = mmap(NULL, STACK, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
        if (p == MAP_FAILED) return f(a);
        mprotect(p, NP_PAGE, PROT_NONE);
        pthread_setspecific(stack_key, p);
        stack = p;
    }
    void *pool = objc_autoreleasePoolPush();
    uint64_t r = gpu_on_stack(f, a, stack + STACK);
    objc_autoreleasePoolPop(pool);
    return r;
}

// A wild pointer from the guest must not take the app down.
static __thread jmp_buf escape;
static __thread volatile sig_atomic_t in_driver;
static void escape_now(void) { _longjmp(escape, 1); }
bool gpu_handle_signal(int sig, void *context) {
#ifdef __APPLE__
    if (!in_driver || sig == SIGUSR1) return false;
    ucontext_t *uc = context;
    printk("GPU: signal %d in the driver, pc=%#llx addr=%#llx\n", sig, (unsigned long long) uc->uc_mcontext->__ss.__pc,
        (unsigned long long) uc->uc_mcontext->__es.__far);
    in_driver = 0;
    uc->uc_mcontext->__ss.__pc = (uintptr_t) escape_now;
    return true;
#else
    return false;
#endif
}

static bool ending(void) { return !current->group || current->group->doing_group_exit; }

// Wait in slices, or a process could not be ended while it waits.
static uint64_t wait_sliced(int command, const uint64_t *a, int timeout) {
    uint64_t args[5];
    memcpy(args, a, (timeout + 1) * sizeof *a);
    uint64_t left = a[timeout];
    for (;;) {
        const uint64_t slice = 50000000;
        args[timeout] = left < slice ? left : slice;
        struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
        uint64_t r = vk_calls[command](args);
        if ((int32_t) r != 2 || left <= slice) return r;   // VK_TIMEOUT
        if (ending()) return LOST;
        struct timespec u; clock_gettime(CLOCK_MONOTONIC, &u);
        uint64_t took = (u.tv_sec - t.tv_sec) * 1000000000ull + u.tv_nsec - t.tv_nsec;
        if (left != UINT64_MAX) left = took < left ? left - took : 0;
    }
}

// Mapped memory becomes part of the guest's address space, so that system
// calls and interpreted code can use it.
static uint64_t memory_size(uint64_t bytes) { return (bytes + NP_PAGE - 1) & ~(uint64_t) (NP_PAGE - 1); }
static void forget_mapping(uint64_t memory) {
    struct process *p = here;
    pthread_mutex_lock(&p->lock);
    struct object *o = find(p, memory);
    uint64_t at = o ? o->mapped : 0, size = o ? o->size : 0;
    if (o) o->mapped = 0;
    pthread_mutex_unlock(&p->lock);
    if (!at) return;
    write_wrlock(&p->mem->lock);
    nmem_unmap(p->mem, PAGE(at), PAGE(size));
    write_wrunlock(&p->mem->lock);
}
static uint64_t map(int command, const uint64_t *a, uint64_t memory, uint64_t offset, uint64_t out) {
    struct process *p = here;
    uint64_t r = vk_calls[command](a);
    if ((int32_t) r < 0) return r;
    pthread_mutex_lock(&p->lock);
    struct object *o = find(p, memory);
    uint64_t size = o ? o->size : 0, at = *(uint64_t *) (uintptr_t) out - offset;
    if (o) o->mapped = at;
    pthread_mutex_unlock(&p->lock);
    if (!size) return r;
    write_wrlock(&p->mem->lock);
    int err = nmem_map_foreign(p->mem, PAGE(at), PAGE(size));
    write_wrunlock(&p->mem->lock);
    if (err < 0) printk("GPU: mapping at %#llx is not usable by system calls (%d)\n", (unsigned long long) at, err);
    return r;
}
#define FIELD(pointer, offset) (*(uint64_t *) (uintptr_t) ((pointer) + (offset)))

static uint64_t dispatch(const uint64_t *b) {
    const uint64_t command = b[0], *a = (void *) (uintptr_t) b[1];
    switch (command) {
        case GPU_LAYER_CREATE: return layer_create(here->mem, a[0], a[1], a[2], a[3], a[4], (void *) (uintptr_t) a[5]);
        case GPU_LAYER_ACQUIRE: return layer_acquire(here->mem, a[0], a[1], a[2], a[3], (void *) (uintptr_t) a[4], ending);
        case GPU_LAYER_PRESENT: return layer_present(here->mem, a[0], a[1], a[2]);
        case GPU_LAYER_DESTROY: layer_destroy(here->mem, a[0]); return 0;
        case VK_WaitForFences: return wait_sliced(VK_WaitForFences, a, 4);
        case VK_WaitSemaphores: return wait_sliced(VK_WaitSemaphores, a, 2);
        case VK_AllocateMemory: {
            uint64_t r = vk_calls[command](a);
            if ((int32_t) r < 0) return r;
            pthread_mutex_lock(&here->lock);
            struct object *o = find(here, *(uint64_t *) (uintptr_t) a[3]);
            if (o) o->size = memory_size(FIELD(a[1], 16));       // allocationSize
            pthread_mutex_unlock(&here->lock);
            return r;
        }
        case VK_MapMemory: return map(command, a, a[1], a[2], a[5]);
        case VK_MapMemory2: return map(command, a, FIELD(a[1], 24), FIELD(a[1], 32), a[2]);
        case VK_FreeMemory: case VK_UnmapMemory: forget_mapping(a[1]); break;
        case VK_UnmapMemory2: forget_mapping(FIELD(a[1], 24)); break;
    }
    return vk_calls[command](a);
}

uint64_t gpu_call(uint64_t command, uint64_t args) {
    struct mem *mem = current->mem;
    if (command == GPU_OPEN) {
        static pthread_once_t once = PTHREAD_ONCE_INIT;
        if (!mem->nm) return (uint64_t) (int64_t) _ENODEV;
        pthread_once(&once, load_driver_once);
        if (!driver_ok) return (uint64_t) (int64_t) _ENODEV;
        if (user_write(args, available, sizeof available)) return (uint64_t) (int64_t) _EFAULT;
        return process_of(mem, true) ? 0 : (uint64_t) (int64_t) _ENOMEM;
    }
    // Threads are never shared between processes, but exec changes mem.
    if (!here || here->mem != mem) here = driver_ok && mem->nm ? process_of(mem, false) : NULL;
    if (!here || here->broken || (command < VK_CALLS ? !vk_functions[command] : command <= GPU_OPEN || command > GPU_LAYER_DESTROY)) return LOST;
    const uint64_t b[2] = {command, args};
    if (_setjmp(escape)) {
        here->broken = true;
        printk("GPU: pid %d crashed in %s\n", current->pid, command < VK_CALLS ? vk_names[command] : "a swapchain");
        deliver_signal(current, SIGSEGV_, SIGINFO_NIL);
        return LOST;
    }
    in_driver = 1;
    uint64_t r = on_big_stack(dispatch, b);
    in_driver = 0;
    return r;
}
