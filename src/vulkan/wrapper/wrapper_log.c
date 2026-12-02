#include <time.h>
#include <errno.h>
#include <link.h>
#include <stdbool.h>
#include <dlfcn.h>
#include <signal.h>
#include <ucontext.h>
#include <unwind.h>
#include <pthread.h>

#include "wrapper_log.h"
#include "wrapper_util.h"

#define PATH_MAX_SIZE 1024
#define WRAPPER_DIR "/sdcard/wrapper"
#define WRAPPER_SHADER_LOG_PATH WRAPPER_DIR "/shaders"
#define WRAPPER_LOG_PATH WRAPPER_DIR "/logs"
#define WRAPPER_VALIDATION_LOG_PATH WRAPPER_DIR "/validation"

static struct wrapper_log wrapper_log_options[] = {
	{"info", WRAPPER_LOG_INFO},
	{"error", WRAPPER_LOG_ERROR},
	{"shader", WRAPPER_LOG_SHADER},
	{"validation", WRAPPER_LOG_VALIDATION},
	{"apidump", WRAPPER_LOG_APIDUMP},
	{NULL, 0}
};

uint64_t wrapper_log_mask;

static void get_formatted_date_time(char *buf, size_t length)
{
   time_t rawtime = time(NULL);
   struct tm tm_buf;
   struct tm *ptm = localtime_r(&rawtime, &tm_buf);   /* logging is multi-threaded */

   /* use the caller's buffer size, and never leave the buffer unset */
   if (!ptm || !strftime(buf, length, "%F_%H-%M-%S", ptm))
      snprintf(buf, length, "%lld", (long long)rawtime);
}

/* Name of the running executable (the part of /proc/self/cmdline after the
 * last '/' or '\'). Always returns a valid, NUL-terminated string. The result
 * is computed once and cached. */
static char executable_name[PATH_MAX_SIZE];

static void resolve_executable_name(void) {
   char *name = executable_name;
   char cmdline[PATH_MAX_SIZE] = { 0 };
   int fd = open("/proc/self/cmdline", O_RDONLY | O_CLOEXEC);

   if (fd != -1) {
      ssize_t n = read(fd, cmdline, sizeof(cmdline) - 1);
      close(fd);
      if (n < 0)
         cmdline[0] = '\0';
   }

   const char *base = cmdline;
   char *ptr = strrchr(cmdline, '/');
   if (ptr)
      base = ptr + 1;
   ptr = strrchr(base, '\\');
   if (ptr)
      base = ptr + 1;

   snprintf(name, sizeof(executable_name), "%s", base[0] ? base : "wrapper");
}

/* Called from several threads (log file, shader dumps, validation log): the
 * name is resolved exactly once and is fully written before anyone reads it. */
char *get_executable_name() {
   static pthread_once_t once = PTHREAD_ONCE_INIT;

   pthread_once(&once, resolve_executable_name);
   return executable_name;
}

static unsigned long long get_debug_flag(const char *option) {
   int index = 0;

   while (wrapper_log_options[index].name != NULL) {
      if (!strcmp(wrapper_log_options[index].name, option))
         return wrapper_log_options[index].value;
         
      index++;
   }

   return 0;
}

static void parse_wrapper_debug_str(const char *wrapper_log_level_env) {
   char *copy, *save = NULL;

   wrapper_log_mask = 0;
   if (!wrapper_log_level_env)
      return;

   /* work on a copy: strtok would chop up the environment variable itself */
   copy = strdup(wrapper_log_level_env);
   if (!copy)
      return;

   for (char *option = strtok_r(copy, ",", &save); option != NULL;
        option = strtok_r(NULL, ",", &save))
      wrapper_log_mask |= get_debug_flag(option);

   free(copy);
}

int get_wrapper_log_level(const char *option) {
    uint64_t flag = get_debug_flag(option);

    if (wrapper_log_mask & flag)
       return 1;

    return 0;
}

static pthread_mutex_t wrapper_log_lock = PTHREAD_MUTEX_INITIALIZER;
static FILE *wrapper_log_file = NULL;
static int wrapper_log_diag = -1;

void write_to_logfile(const char *fmt, const char *level, ...) {
   va_list va_args;

   pthread_mutex_lock(&wrapper_log_lock);
   va_start(va_args, level);

   if (!wrapper_log_file) {
      char *wrapper_log_filename = getenv("WRAPPER_LOG_FILE");
      char date[256];

      get_formatted_date_time(date, 256);
      
      char default_filename[PATH_MAX_SIZE * 2];
      if (!wrapper_log_filename) {
         snprintf(default_filename, sizeof(default_filename), "%s/%s_%s",
                  WRAPPER_LOG_PATH, get_executable_name(), date);
         wrapper_log_filename = default_filename;
      }

      if (!strcmp("stdout", wrapper_log_filename)) {
         wrapper_log_file = stdout;
       }
       else {
         wrapper_log_file = fopen(wrapper_log_filename, "w");
       } 
   }

   if (wrapper_log_file) {
      fprintf(wrapper_log_file, "[%s]: ", level);
      vfprintf(wrapper_log_file, fmt, va_args);
      fprintf(wrapper_log_file, "\n");
      fflush(wrapper_log_file);
   }

   /* When WRAPPER_DIAG is on, also emit to stderr — which for a D3D process is
    * redirected into the single per-game diag file, so the wrapper's own
    * decisions (faked extensions, disabled features) join the device report and
    * the vkd3d/DXVK output in one shareable file. */
   if (wrapper_log_diag == -1)
      wrapper_log_diag = getenv("WRAPPER_DIAG") ? atoi(getenv("WRAPPER_DIAG")) : 0;
   if (wrapper_log_diag) {
      va_list va2;
      va_start(va2, level);
      fprintf(stderr, "[%s]: ", level);
      vfprintf(stderr, fmt, va2);
      fprintf(stderr, "\n");
      va_end(va2);
   }

   va_end(va_args);
   pthread_mutex_unlock(&wrapper_log_lock);
}

void init_wrapper_logging()
{
   char *wrapper_log_level_env = getenv("WRAPPER_LOG_LEVEL");
   parse_wrapper_debug_str(wrapper_log_level_env);

   if (!wrapper_log_mask && !getenv("WRAPPER_LOG_FILE"))
      return;

   CREATE_FOLDER(WRAPPER_DIR, 0770);
   CREATE_FOLDER(WRAPPER_LOG_PATH, 0770);
   CREATE_FOLDER(WRAPPER_SHADER_LOG_PATH, 0770);
   CREATE_FOLDER(WRAPPER_VALIDATION_LOG_PATH, 0770);
}

void dump_shader_code(const uint32_t *code, size_t size) {
   char file[PATH_MAX_SIZE * 2];
   static int index = 0;
   static pthread_mutex_t dump_lock = PTHREAD_MUTEX_INITIALIZER;

   pthread_mutex_lock(&dump_lock);

   snprintf(file, sizeof(file), "%s/%s_shader_%d.spv",
            WRAPPER_SHADER_LOG_PATH, get_executable_name(), index);

   FILE *fp = fopen(file, "wb");
   if (fp) {
      fwrite(code, 1, size, fp);
      fclose(fp);
   }

   index++;
   pthread_mutex_unlock(&dump_lock);
}

VKAPI_ATTR VkBool32 VKAPI_CALL
wrapper_debug_utils_messenger(VkDebugUtilsMessageSeverityFlagBitsEXT messageSeverity,
                              VkDebugUtilsMessageTypeFlagsEXT messageTypes,
                              const VkDebugUtilsMessengerCallbackDataEXT *callbackData,
                              void *userData)
{
   static FILE *vvl_log_file = NULL;
   static pthread_mutex_t vvl_lock = PTHREAD_MUTEX_INITIALIZER;
   const char* messageIdName = callbackData->pMessageIdName;
   int32_t messageIdNumber = callbackData->messageIdNumber;
   const char* message = callbackData->pMessage;

   /* the validation layer calls this from any thread; without the lock two
    * threads can both open the log file (and one handle is lost) */
   pthread_mutex_lock(&vvl_lock);

   if (!vvl_log_file) {
       char date[256];
       char vvl_log_filename[PATH_MAX_SIZE * 2];

       get_formatted_date_time(date, 256);

       snprintf(vvl_log_filename, sizeof(vvl_log_filename), "%s/%s_%s",
                WRAPPER_VALIDATION_LOG_PATH, get_executable_name(), date);
       vvl_log_file = fopen(vvl_log_filename, "w");
   }

   if (vvl_log_file) {
      fprintf(vvl_log_file, "[%s] Code %i : %s\n", messageIdName ? messageIdName : "",
              messageIdNumber, message ? message : "");
      fflush(vvl_log_file);
   }

   pthread_mutex_unlock(&vvl_lock);

   return 0;
}


/* ------------------------------------------------------------ crash logger */

static struct sigaction crash_old[NSIG];
static uintptr_t crash_lo, crash_hi;       /* address range of this library */
static volatile sig_atomic_t crash_busy;

static int
crash_phdr_cb(struct dl_phdr_info *info, size_t size, void *data)
{
   uintptr_t addr = (uintptr_t)data;
   uintptr_t lo = (uintptr_t)-1, hi = 0;
   bool contains = false;

   (void)size;
   for (int i = 0; i < info->dlpi_phnum; i++) {
      const ElfW(Phdr) *ph = &info->dlpi_phdr[i];
      if (ph->p_type != PT_LOAD)
         continue;
      uintptr_t a = info->dlpi_addr + ph->p_vaddr;
      uintptr_t b = a + ph->p_memsz;
      if (a < lo) lo = a;
      if (b > hi) hi = b;
      if (addr >= a && addr < b)
         contains = true;
   }
   if (!contains)
      return 0;
   crash_lo = lo;
   crash_hi = hi;
   return 1;
}

/* A signal handler must not call stdio, pthread mutexes, dladdr, malloc, or
 * the unwinder.  The old implementation did all of those through
 * write_to_logfile() and _Unwind_Backtrace().  If the original fault happened
 * while one of those facilities was in use, the logger could deadlock or fault
 * recursively (the repeated 0x1, 0x2, ... fault addresses seen in reports).
 * Keep this path strictly async-signal-safe and let Android's debuggerd produce
 * the full tombstone/backtrace. */

static void
crash_write_all(const char *buf, size_t len)
{
   while (len) {
      ssize_t n = write(STDERR_FILENO, buf, len);
      if (n <= 0)
         return;
      buf += n;
      len -= (size_t)n;
   }
}

static size_t
crash_append_text(char *buf, size_t pos, const char *text)
{
   while (*text)
      buf[pos++] = *text++;
   return pos;
}

static size_t
crash_append_uint(char *buf, size_t pos, unsigned value)
{
   char digits[16];
   unsigned n = 0;
   do {
      digits[n++] = '0' + value % 10;
      value /= 10;
   } while (value && n < sizeof(digits));
   while (n)
      buf[pos++] = digits[--n];
   return pos;
}

static size_t
crash_append_hex(char *buf, size_t pos, uintptr_t value)
{
   static const char hex[] = "0123456789abcdef";
   char digits[2 * sizeof(value)];
   unsigned n = 0;
   do {
      digits[n++] = hex[value & 0xf];
      value >>= 4;
   } while (value && n < sizeof(digits));
   pos = crash_append_text(buf, pos, "0x");
   while (n)
      buf[pos++] = digits[--n];
   return pos;
}

static void
crash_write_report(int sig, uintptr_t fault, uintptr_t pc, uintptr_t lr)
{
   char line[192];
   size_t n = 0;

   n = crash_append_text(line, n, "[wrapper] CRASH signal=");
   n = crash_append_uint(line, n, (unsigned)sig);
   n = crash_append_text(line, n, " fault=");
   n = crash_append_hex(line, n, fault);
   n = crash_append_text(line, n, " pc=");
   n = crash_append_hex(line, n, pc);
   n = crash_append_text(line, n, " lr=");
   n = crash_append_hex(line, n, lr);
   line[n++] = '\n';
   crash_write_all(line, n);
}

static void
crash_handler(int sig, siginfo_t *si, void *uc)
{
   uintptr_t pc = 0, lr = 0, fault = si ? (uintptr_t)si->si_addr : 0;

#if defined(__aarch64__)
   if (uc) {
      pc = ((ucontext_t *)uc)->uc_mcontext.pc;
      lr = ((ucontext_t *)uc)->uc_mcontext.regs[30];
   }
#elif defined(__x86_64__)
   if (uc)
      pc = ((ucontext_t *)uc)->uc_mcontext.gregs[REG_RIP];
#endif

   /* Only report likely real faults, not Wine's intentional guard-page
    * exceptions.  sig_atomic_t makes the recursion guard signal-safe. */
   if (!crash_busy &&
       (fault < 0x10000 || pc < 0x1000 ||
        (pc >= crash_lo && pc < crash_hi))) {
      crash_busy = 1;
      crash_write_report(sig, fault, pc, lr);
   }

   /* Preserve the handler installed by Wine/debuggerd/the emulator.  The
    * sa_handler and sa_sigaction members share a union, so test DFL/IGN before
    * branching on SA_SIGINFO.  Otherwise an old SA_SIGINFO disposition of
    * SIG_DFL can be mistaken for a NULL callback and the faulting instruction
    * is retried indefinitely instead of terminating through the default action. */
   const struct sigaction *old = &crash_old[sig];
   if (old->sa_handler == SIG_DFL || old->sa_handler == SIG_IGN ||
       old->sa_handler == NULL) {
      struct sigaction dfl = {0};
      dfl.sa_handler = SIG_DFL;
      sigemptyset(&dfl.sa_mask);
      sigaction(sig, &dfl, NULL);
      raise(sig);
   } else if (old->sa_flags & SA_SIGINFO) {
      old->sa_sigaction(sig, si, uc);
   } else {
      old->sa_handler(sig);
   }
}

static void
crash_install(void)
{
   static const int signals[] = { SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT };
   struct sigaction sa;
   const char *env = getenv("WRAPPER_CRASH_LOG");

   if (env && !atoi(env))
      return;

   dl_iterate_phdr(crash_phdr_cb, (void *)(uintptr_t)&crash_install);

   memset(&sa, 0, sizeof(sa));
   sa.sa_sigaction = crash_handler;
   sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
   sigemptyset(&sa.sa_mask);
   for (unsigned i = 0; i < sizeof(signals) / sizeof(signals[0]); i++)
      sigaction(signals[i], &sa, &crash_old[signals[i]]);
}

void
wrapper_crash_log_init(void)
{
   static pthread_once_t once = PTHREAD_ONCE_INIT;

   pthread_once(&once, crash_install);
}
