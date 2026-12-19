// =============================================================================
// vcrexx_inject.cpp — Safe manual post-boot ptrace injector for mediaserver
//   - Injects libvcrexx_media.so into target PID (supports armeabi-v7a & arm64-v8a)
//   - Resolves exported `g_vcx_media_cfg` via ELF symbol table (no local ctor run)
//   - Verifies magic 0x5643584D ("VCXM") in remote memory via /proc/<pid>/mem
//   - Syncs live /data/adb/vcrexx/cfg -> target memory using seqlock (zero sepolicy!)
//   - On SIGINT/SIGTERM: cleanly sets enabled=0 before exiting
// =============================================================================
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <android/dlext.h>
#include <dlfcn.h>
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/ptrace.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

struct LiveCfg {
    int32_t enabled;
    float pitch;
    float formant_st;
    float hpf_hz;
    float chest_db;
    float pres_db;
    float air_db;
    float robot;
    float radio;
    float echo;
    float gain;
    float makeup;
    float gate;
    int32_t flatten;
    float flat_hz;
};

struct SharedCfg {
    uint32_t seq;
    uint32_t magic;
    LiveCfg cfg;
};

static volatile sig_atomic_t g_stop = 0;
static void on_sig(int) { g_stop = 1; }

static uintptr_t find_module_base(pid_t pid, const char* substr) {
    char path[64];
    if (pid <= 0) std::snprintf(path, sizeof(path), "/proc/self/maps");
    else std::snprintf(path, sizeof(path), "/proc/%d/maps", pid);
    FILE* f = std::fopen(path, "r");
    if (!f) return 0;
    char line[512];
    uintptr_t addr = 0;
    while (std::fgets(line, sizeof(line), f)) {
        if (std::strstr(line, substr)) {
            addr = static_cast<uintptr_t>(std::strtoull(line, nullptr, 16));
            break;
        }
    }
    std::fclose(f);
    return addr;
}

static uintptr_t find_module_base_exact(pid_t pid, const char* lib_file) {
    char path[64];
    if (pid <= 0) std::snprintf(path, sizeof(path), "/proc/self/maps");
    else std::snprintf(path, sizeof(path), "/proc/%d/maps", pid);
    FILE* f = std::fopen(path, "r");
    if (!f) return 0;
    char line[512];
    uintptr_t addr = 0;
    const size_t nlen = std::strlen(lib_file);
    while (std::fgets(line, sizeof(line), f)) {
        // Trim newline
        size_t l = std::strlen(line);
        while (l > 0 && (line[l - 1] == '\n' || line[l - 1] == '\r')) line[--l] = '\0';
        // Match exact filename at end of line (preceded by '/')
        if (l > nlen && std::strcmp(line + l - nlen, lib_file) == 0 && line[l - nlen - 1] == '/') {
            addr = static_cast<uintptr_t>(std::strtoull(line, nullptr, 16));
            break;
        }
    }
    std::fclose(f);
    return addr;
}

static uintptr_t find_remote_func(pid_t pid, const char* /*lib_name*/, void* local_func) {
    uintptr_t target = reinterpret_cast<uintptr_t>(local_func);
#if defined(__arm__)
    uintptr_t lookup = target & ~1U;
#else
    uintptr_t lookup = target;
#endif
    FILE* f = std::fopen("/proc/self/maps", "r");
    if (!f) return 0;
    char line[512];
    char match_name[128] = {0};
    uintptr_t local_base = 0;
    bool found = false;
    while (std::fgets(line, sizeof(line), f)) {
        unsigned long long s = 0, e = 0, off = 0;
        if (std::sscanf(line, "%llx-%llx %*s %llx", &s, &e, &off) != 3) continue;
        if (lookup >= s && lookup < e) {
            // Take the filename at end of line
            size_t l = std::strlen(line);
            while (l > 0 && (line[l - 1] == '\n' || line[l - 1] == '\r')) line[--l] = '\0';
            const char* slash = std::strrchr(line, '/');
            if (!slash) break;
            std::strncpy(match_name, slash + 1, sizeof(match_name) - 1);
            // Keep exact first segment base (matches find_module_base_exact on target)
            local_base = 0;
            found = true;
            break;
        }
    }
    std::fclose(f);
    if (!found || match_name[0] == '\0') return 0;

    local_base = find_module_base_exact(0, match_name);
    uintptr_t remote_base = find_module_base_exact(pid, match_name);
    if (!local_base || !remote_base) return 0;
    uintptr_t sym_off = target - local_base;
    uintptr_t res = remote_base + sym_off;
    std::printf("[*] sym %s: local=%p base=%p off=0x%lx -> remote=%p (rbase=%p)\n",
                match_name, local_func, reinterpret_cast<void*>(local_base),
                static_cast<unsigned long>(sym_off), reinterpret_cast<void*>(res),
                reinterpret_cast<void*>(remote_base));
    return res;
}

static bool ptrace_read_cstr(pid_t pid, uintptr_t addr, char* out, size_t max_len) {
    if (!addr || !out || max_len == 0) return false;
    char mem_path[64];
    std::snprintf(mem_path, sizeof(mem_path), "/proc/%d/mem", pid);
    int fd = open(mem_path, O_RDONLY);
    if (fd < 0) return false;
    ssize_t n = pread64(fd, out, max_len - 1, static_cast<off64_t>(addr));
    close(fd);
    if (n <= 0) return false;
    out[n] = '\0';
    return true;
}

static bool ptrace_write(pid_t pid, uintptr_t addr, const void* data, size_t len) {
    const uint8_t* p = static_cast<const uint8_t*>(data);
    size_t i = 0;
    while (i < len) {
        long word = 0;
        size_t chunk = (len - i < sizeof(long)) ? (len - i) : sizeof(long);
        if (chunk < sizeof(long)) {
            errno = 0;
            word = ptrace(PTRACE_PEEKDATA, pid, reinterpret_cast<void*>(addr + i), nullptr);
            if (errno != 0) return false;
        }
        std::memcpy(&word, p + i, chunk);
        if (ptrace(PTRACE_POKEDATA, pid, reinterpret_cast<void*>(addr + i), reinterpret_cast<void*>(word)) != 0) {
            return false;
        }
        i += sizeof(long);
    }
    return true;
}

#if defined(__aarch64__)
struct MyRegs {
    uint64_t regs[31];
    uint64_t sp;
    uint64_t pc;
    uint64_t pstate;
};
static bool get_regs(pid_t pid, MyRegs* r) {
    struct iovec iov{r, sizeof(*r)};
    return ptrace(PTRACE_GETREGSET, pid, reinterpret_cast<void*>(NT_PRSTATUS), &iov) == 0;
}
static bool set_regs(pid_t pid, const MyRegs* r) {
    struct iovec iov{const_cast<MyRegs*>(r), sizeof(*r)};
    return ptrace(PTRACE_SETREGSET, pid, reinterpret_cast<void*>(NT_PRSTATUS), &iov) == 0;
}
static bool remote_call(pid_t pid, uintptr_t func, const uintptr_t* args, int argc, uintptr_t* ret_out) {
    MyRegs r{};
    if (!get_regs(pid, &r)) return false;
    for (int i = 0; i < argc && i < 8; ++i) r.regs[i] = args[i];
    r.regs[30] = 0; // lr = 0 -> SIGSEGV caught after return
    r.pc = func;
    if (!set_regs(pid, &r)) return false;
    if (ptrace(PTRACE_CONT, pid, nullptr, nullptr) != 0) return false;
    int status = 0;
    if (waitpid(pid, &status, WUNTRACED) < 0) return false;
    while (WIFSTOPPED(status) && WSTOPSIG(status) != SIGSEGV) {
        if (ptrace(PTRACE_CONT, pid, nullptr, nullptr) != 0) return false;
        if (waitpid(pid, &status, WUNTRACED) < 0) return false;
    }
    if (!get_regs(pid, &r)) return false;
    if (static_cast<uintptr_t>(r.pc) != 0) {
        std::fprintf(stderr, "[!] remote_call faulted at pc=%p lr=%p x0=%p (sig=%d)\n",
                     reinterpret_cast<void*>(r.pc),
                     reinterpret_cast<void*>(r.regs[30]),
                     reinterpret_cast<void*>(r.regs[0]),
                     WIFSTOPPED(status) ? WSTOPSIG(status) : -1);
        return false;
    }
    if (ret_out) *ret_out = static_cast<uintptr_t>(r.regs[0]);
    return true;
}
#elif defined(__arm__)
struct MyRegs {
    long uregs[18];
};
static bool get_regs(pid_t pid, MyRegs* r) {
    return ptrace(PTRACE_GETREGS, pid, nullptr, r) == 0;
}
static bool set_regs(pid_t pid, const MyRegs* r) {
    return ptrace(PTRACE_SETREGS, pid, nullptr, r) == 0;
}
static bool remote_call(pid_t pid, uintptr_t func, const uintptr_t* args, int argc, uintptr_t* ret_out) {
    MyRegs r{};
    if (!get_regs(pid, &r)) return false;
    int i = 0;
    for (; i < argc && i < 4; ++i) r.uregs[i] = static_cast<long>(args[i]);
    if (argc > 4) {
        int extra = argc - 4;
        r.uregs[13] -= extra * sizeof(uintptr_t);
        if (!ptrace_write(pid, static_cast<uintptr_t>(r.uregs[13]), args + 4, extra * sizeof(uintptr_t))) {
            return false;
        }
    }
    if (func & 1U) {
        r.uregs[15] = static_cast<long>(func & ~1U);
        r.uregs[16] |= (1L << 5); // Thumb
    } else {
        r.uregs[15] = static_cast<long>(func);
        r.uregs[16] &= ~(1L << 5); // ARM
    }
    r.uregs[14] = 0; // lr = 0 -> SIGSEGV caught after return
    if (!set_regs(pid, &r)) return false;
    if (ptrace(PTRACE_CONT, pid, nullptr, nullptr) != 0) return false;
    int status = 0;
    if (waitpid(pid, &status, WUNTRACED) < 0) return false;
    while (WIFSTOPPED(status) && WSTOPSIG(status) != SIGSEGV) {
        if (ptrace(PTRACE_CONT, pid, nullptr, nullptr) != 0) return false;
        if (waitpid(pid, &status, WUNTRACED) < 0) return false;
    }
    if (!get_regs(pid, &r)) return false;
    if (static_cast<uintptr_t>(r.uregs[15]) != 0) {
        std::fprintf(stderr, "[!] remote_call faulted at pc=%p lr=%p r0=%p (sig=%d)\n",
                     reinterpret_cast<void*>(r.uregs[15]),
                     reinterpret_cast<void*>(r.uregs[14]),
                     reinterpret_cast<void*>(r.uregs[0]),
                     WIFSTOPPED(status) ? WSTOPSIG(status) : -1);
        return false;
    }
    if (ret_out) *ret_out = static_cast<uintptr_t>(r.uregs[0]);
    return true;
}
#else
#error "Unsupported architecture"
#endif

// Parse ELF symbol vaddr offset relative to lowest PT_LOAD p_vaddr
static uintptr_t elf_symbol_offset(const char* path, const char* sym_name) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return 0;
    struct stat st{};
    if (fstat(fd, &st) != 0 || st.st_size <= 0) { close(fd); return 0; }
    uint8_t* map = static_cast<uint8_t*>(mmap(nullptr, static_cast<size_t>(st.st_size), PROT_READ, MAP_PRIVATE, fd, 0));
    close(fd);
    if (map == MAP_FAILED) return 0;

    uintptr_t result = 0;
#if defined(__aarch64__)
    using Ehdr = Elf64_Ehdr;
    using Phdr = Elf64_Phdr;
    using Shdr = Elf64_Shdr;
    using Sym  = Elf64_Sym;
#else
    using Ehdr = Elf32_Ehdr;
    using Phdr = Elf32_Phdr;
    using Shdr = Elf32_Shdr;
    using Sym  = Elf32_Sym;
#endif
    const Ehdr* eh = reinterpret_cast<const Ehdr*>(map);
    uintptr_t load_bias = 0;
    bool got_bias = false;
    for (int i = 0; i < eh->e_phnum; ++i) {
        const Phdr* ph = reinterpret_cast<const Phdr*>(map + eh->e_phoff + i * eh->e_phentsize);
        if (ph->p_type == PT_LOAD && (!got_bias || ph->p_vaddr < load_bias)) {
            load_bias = ph->p_vaddr;
            got_bias = true;
        }
    }
    const Shdr* shdrs = reinterpret_cast<const Shdr*>(map + eh->e_shoff);
    for (int i = 0; i < eh->e_shnum; ++i) {
        if (shdrs[i].sh_type == SHT_DYNSYM || shdrs[i].sh_type == SHT_SYMTAB) {
            const Shdr* str_sh = &shdrs[shdrs[i].sh_link];
            const char* strtab = reinterpret_cast<const char*>(map + str_sh->sh_offset);
            const Sym* syms = reinterpret_cast<const Sym*>(map + shdrs[i].sh_offset);
            size_t count = shdrs[i].sh_size / sizeof(Sym);
            for (size_t k = 0; k < count; ++k) {
                const char* name = strtab + syms[k].st_name;
                if (std::strcmp(name, sym_name) == 0 && syms[k].st_value != 0) {
                    result = static_cast<uintptr_t>(syms[k].st_value) - load_bias;
                    break;
                }
            }
            if (result != 0) break;
        }
    }
    munmap(map, static_cast<size_t>(st.st_size));
    return result;
}

static bool parse_cfg_file(const char* path, LiveCfg* out) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return false;
    char line[256];
    ssize_t n = read(fd, line, sizeof(line) - 1);
    close(fd);
    if (n <= 0) return false;
    line[n] = '\0';
    int en = 0, fl = 0;
    LiveCfg tmp{};
    int got = std::sscanf(line, "%d %f %f %f %f %f %f %f %f %f %f %f %f %d %f",
                          &en, &tmp.pitch, &tmp.formant_st, &tmp.hpf_hz,
                          &tmp.chest_db, &tmp.pres_db, &tmp.air_db,
                          &tmp.robot, &tmp.radio, &tmp.echo,
                          &tmp.gain, &tmp.makeup, &tmp.gate,
                          &fl, &tmp.flat_hz);
    if (got >= 15) {
        tmp.enabled = (en != 0) ? 1 : 0;
        tmp.flatten = (fl != 0) ? 1 : 0;
        *out = tmp;
        return true;
    }
    return false;
}

static bool write_remote_cfg(int mem_fd, uintptr_t remote_addr, uint32_t* seq, const LiveCfg& c) {
    uint32_t s1 = (*seq) + 1;
    if (pwrite64(mem_fd, &s1, sizeof(s1), static_cast<off64_t>(remote_addr)) != sizeof(s1)) return false;
    off64_t cfg_off = static_cast<off64_t>(remote_addr + offsetof(SharedCfg, cfg));
    if (pwrite64(mem_fd, &c, sizeof(c), cfg_off) != sizeof(c)) return false;
    uint32_t s2 = (*seq) + 2;
    if (pwrite64(mem_fd, &s2, sizeof(s2), static_cast<off64_t>(remote_addr)) != sizeof(s2)) return false;
    *seq = s2;
    return true;
}

static pid_t find_pid_by_name(const char* name) {
    char cmd[128];
    std::snprintf(cmd, sizeof(cmd), "pidof %s", name);
    FILE* p = popen(cmd, "r");
    if (!p) return -1;
    int pid = -1;
    if (std::fscanf(p, "%d", &pid) != 1) pid = -1;
    pclose(p);
    return static_cast<pid_t>(pid);
}

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "Usage: %s <libvcrexx_media.so path> [cfg path] [target name]\n", argv[0]);
        return 1;
    }
    const char* so_path = argv[1];
    const char* cfg_path = (argc >= 3) ? argv[2] : "/data/adb/vcrexx/cfg";
    const char* target = (argc >= 4) ? argv[3] : "mediaserver";

    pid_t pid = find_pid_by_name(target);
    if (pid <= 0) {
        std::fprintf(stderr, "[!] Target '%s' not running\n", target);
        return 1;
    }
    std::printf("[*] Target %s pid=%d\n", target, pid);

    // Inject only if not already loaded in target
    uintptr_t so_base = find_module_base(pid, "libvcrexx_media.so");
    if (!so_base) {
        uintptr_t remote_mmap = find_remote_func(pid, "libc.so", reinterpret_cast<void*>(mmap));
        uintptr_t remote_open = find_remote_func(pid, "libc.so", reinterpret_cast<void*>(open));
        uintptr_t remote_close = find_remote_func(pid, "libc.so", reinterpret_cast<void*>(close));
        uintptr_t remote_dlopen = find_remote_func(pid, "libdl.so", reinterpret_cast<void*>(dlopen));
        uintptr_t remote_dlopen_ext = find_remote_func(pid, "libdl.so", reinterpret_cast<void*>(android_dlopen_ext));
        if (!remote_mmap || !remote_open || !remote_close || !remote_dlopen) {
            std::fprintf(stderr, "[!] Failed to resolve remote libc/libdl funcs\n");
            return 1;
        }
        if (ptrace(PTRACE_ATTACH, pid, nullptr, nullptr) != 0) {
            std::perror("ptrace attach");
            return 1;
        }
        int status = 0;
        waitpid(pid, &status, WUNTRACED);

        MyRegs saved{};
        if (!get_regs(pid, &saved)) {
            std::perror("get_regs");
            ptrace(PTRACE_DETACH, pid, nullptr, nullptr);
            return 1;
        }

        uintptr_t mmap_args[6] = {0, 0x1000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, 0, 0};
        uintptr_t remote_buf = 0;
        if (!remote_call(pid, remote_mmap, mmap_args, 6, &remote_buf) || !remote_buf || remote_buf == static_cast<uintptr_t>(-1)) {
            std::fprintf(stderr, "[!] Remote mmap failed: %p\n", reinterpret_cast<void*>(remote_buf));
            set_regs(pid, &saved);
            ptrace(PTRACE_DETACH, pid, nullptr, nullptr);
            return 1;
        }

        if (!ptrace_write(pid, remote_buf, so_path, std::strlen(so_path) + 1)) {
            std::fprintf(stderr, "[!] Failed to write so_path into remote memory\n");
            set_regs(pid, &saved);
            ptrace(PTRACE_DETACH, pid, nullptr, nullptr);
            return 1;
        }

        uintptr_t remote_dlerror = find_remote_func(pid, "libdl.so", reinterpret_cast<void*>(dlerror));
        uintptr_t remote_loader_ext = 0;
        void* local_loader_ext = dlsym(RTLD_DEFAULT, "__loader_android_dlopen_ext");
        if (local_loader_ext) {
            remote_loader_ext = find_remote_func(pid, "linker", local_loader_ext);
        }
        uintptr_t caller_addr = find_module_base(pid, "libaudioclient.so");
        if (!caller_addr) caller_addr = find_module_base(pid, "mediaserver");

        const char* soname = std::strrchr(so_path, '/');
        soname = soname ? (soname + 1) : so_path;
        uintptr_t remote_soname = remote_buf + 0x200;
        uintptr_t remote_ext = remote_buf + 0x400;
        ptrace_write(pid, remote_soname, soname, std::strlen(soname) + 1);

        // Step 1: open(so_path, O_RDONLY, 0) inside mediaserver
        uintptr_t open_args[3] = {remote_buf, O_RDONLY, 0};
        uintptr_t remote_fd_u = static_cast<uintptr_t>(-1);
        bool open_ok = remote_call(pid, remote_open, open_args, 3, &remote_fd_u);
        int remote_fd = static_cast<int>(static_cast<intptr_t>(remote_fd_u));
        std::printf("[*] remote open('%s') ok=%d fd=%d\n", so_path, open_ok ? 1 : 0, remote_fd);

        uintptr_t handle = 0;
        bool ok = false;
        if (open_ok && remote_fd >= 0) {
            android_dlextinfo ext{};
            ext.flags = ANDROID_DLEXT_USE_LIBRARY_FD;
            ext.library_fd = remote_fd;
            ptrace_write(pid, remote_ext, &ext, sizeof(ext));

            if (remote_loader_ext && caller_addr) {
                uintptr_t args4[4] = {remote_soname, RTLD_NOW | RTLD_GLOBAL, remote_ext, caller_addr};
                ok = remote_call(pid, remote_loader_ext, args4, 4, &handle);
                std::printf("[*] __loader_android_dlopen_ext ok=%d handle=%p\n", ok ? 1 : 0, reinterpret_cast<void*>(handle));
            }
            if (!handle && remote_dlopen_ext) {
                uintptr_t args3[3] = {remote_soname, RTLD_NOW | RTLD_GLOBAL, remote_ext};
                ok = remote_call(pid, remote_dlopen_ext, args3, 3, &handle);
                std::printf("[*] android_dlopen_ext ok=%d handle=%p\n", ok ? 1 : 0, reinterpret_cast<void*>(handle));
            }
            // Close fd in remote process
            uintptr_t close_args[1] = {static_cast<uintptr_t>(remote_fd)};
            remote_call(pid, remote_close, close_args, 1, nullptr);
        }

        char err_buf[256] = {0};
        if (!handle && remote_dlerror) {
            uintptr_t err_ptr = 0;
            if (remote_call(pid, remote_dlerror, nullptr, 0, &err_ptr) && err_ptr) {
                ptrace_read_cstr(pid, err_ptr, err_buf, sizeof(err_buf));
            }
        }
        set_regs(pid, &saved);
        ptrace(PTRACE_DETACH, pid, nullptr, nullptr);

        if (!open_ok || remote_fd < 0) {
            std::fprintf(stderr, "[!] Remote open failed (ok=%d fd=%d) - check SELinux/permissions\n",
                         open_ok ? 1 : 0, remote_fd);
            return 1;
        }
        if (!ok || !handle) {
            std::fprintf(stderr, "[!] Remote dlopen_ext failed (ok=%d handle=%p err='%s')\n",
                         ok ? 1 : 0, reinterpret_cast<void*>(handle), err_buf[0] ? err_buf : "none");
            return 1;
        }
        std::printf("[+] Injected! handle=%p\n", reinterpret_cast<void*>(handle));
        so_base = find_module_base(pid, "libvcrexx_media.so");
    } else {
        std::printf("[*] libvcrexx_media.so already loaded at %p\n", reinterpret_cast<void*>(so_base));
    }

    uintptr_t sym_off = elf_symbol_offset(so_path, "g_vcx_media_cfg");
    if (!so_base || !sym_off) {
        std::fprintf(stderr, "[!] Missing base (%p) or symbol offset (%p)\n",
                     reinterpret_cast<void*>(so_base), reinterpret_cast<void*>(sym_off));
        return 1;
    }
    uintptr_t remote_cfg = so_base + sym_off;

    char mem_path[64];
    std::snprintf(mem_path, sizeof(mem_path), "/proc/%d/mem", pid);
    int mem_fd = open(mem_path, O_RDWR);
    if (mem_fd < 0) {
        std::perror("open /proc/<pid>/mem");
        return 1;
    }

    SharedCfg cur{};
    if (pread64(mem_fd, &cur, sizeof(cur), static_cast<off64_t>(remote_cfg)) != sizeof(cur) ||
        cur.magic != 0x5643584DU) {
        std::fprintf(stderr, "[!] Remote magic mismatch (got 0x%x, expected 0x5643584d)\n", cur.magic);
        close(mem_fd);
        return 1;
    }

    uint32_t seq = cur.seq;
    std::signal(SIGINT, on_sig);
    std::signal(SIGTERM, on_sig);
    std::printf("[+] Live config sync active (%s -> %s @ %p). Ctrl+C to stop.\n",
                cfg_path, target, reinterpret_cast<void*>(remote_cfg));

    time_t last_mtime = 0;
    while (!g_stop) {
        if (kill(pid, 0) != 0) {
            std::printf("[!] Target %s exited\n", target);
            break;
        }
        struct stat st{};
        if (stat(cfg_path, &st) == 0 && st.st_mtime != last_mtime) {
            LiveCfg tmp{};
            if (parse_cfg_file(cfg_path, &tmp)) {
                if (write_remote_cfg(mem_fd, remote_cfg, &seq, tmp)) {
                    last_mtime = st.st_mtime;
                    std::printf("[*] Synced en=%d pitch=%.2f fmt=%.2f flat=%d flat_hz=%.0f\n",
                                tmp.enabled, tmp.pitch, tmp.formant_st, tmp.flatten, tmp.flat_hz);
                    std::fflush(stdout);
                }
            }
        }
        sleep(1);
    }

    // Cleanly disable DSP on exit
    LiveCfg off{};
    off.enabled = 0;
    off.pitch = 1.0f;
    off.hpf_hz = 75.0f;
    off.gain = 1.0f;
    off.makeup = 1.0f;
    off.gate = 0.00177828f;
    off.flat_hz = 115.0f;
    write_remote_cfg(mem_fd, remote_cfg, &seq, off);
    close(mem_fd);
    std::printf("[*] Stopped cleanly (DSP disabled).\n");
    return 0;
}
