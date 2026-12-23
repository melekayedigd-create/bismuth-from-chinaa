// Asks Android to run the drawing thread first and at a higher clock speed.

#include "Speed.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <dlfcn.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>

// Android's performance hints exist since Android 13, so they are looked up while running.
// Older versions simply skip them.
void speed::frameWork(long long nanoseconds) {
    using GetManager = void* (*)();
    using CreateSession = void* (*)(void*, int32_t const*, size_t, int64_t);
    using Report = int (*)(void*, int64_t);

    static void* session = nullptr;
    static Report report = nullptr;
    static int thread = 0;

    int current = static_cast<int>(syscall(SYS_gettid));
    if (thread != current) {
        thread = current;
        session = nullptr;
        setpriority(PRIO_PROCESS, static_cast<id_t>(current), -10); // fails quietly if not allowed

        if (void* lib = dlopen("libandroid.so", RTLD_NOW)) {
            auto manager = reinterpret_cast<GetManager>(dlsym(lib, "APerformanceHint_getManager"));
            auto create = reinterpret_cast<CreateSession>(dlsym(lib, "APerformanceHint_createSession"));
            report = reinterpret_cast<Report>(dlsym(lib, "APerformanceHint_reportActualWorkDuration"));
            if (manager && create && report) {
                if (void* m = manager()) {
                    int32_t id = current;
                    session = create(m, &id, 1, 6'000'000); // aim for 6 ms, well under a 60 FPS frame
                }
            }
        }
    }
    if (session && report) report(session, std::max(nanoseconds, 1LL));
}
