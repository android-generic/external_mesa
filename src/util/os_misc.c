/**************************************************************************
 *
 * Copyright 2008-2010 VMware, Inc.
 * All Rights Reserved.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the
 * "Software"), to deal in the Software without restriction, including
 * without limitation the rights to use, copy, modify, merge, publish,
 * distribute, sub license, and/or sell copies of the Software, and to
 * permit persons to whom the Software is furnished to do so, subject to
 * the following conditions:
 *
 * The above copyright notice and this permission notice (including the
 * next paragraph) shall be included in all copies or substantial portions
 * of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS
 * OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
 * MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NON-INFRINGEMENT.
 * IN NO EVENT SHALL VMWARE AND/OR ITS SUPPLIERS BE LIABLE FOR
 * ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,
 * TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE
 * SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
 *
 **************************************************************************/


#include "hash_table.h"
#include "macros.h"
#include "os_misc.h"
#include "os_file.h"
#include "ralloc.h"
#include "simple_mtx.h"
#include "u_debug.h"

#include <stdarg.h>


#if DETECT_OS_WINDOWS

#include <windows.h>
#include <stdio.h>
#include <stdlib.h>

#else

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <inttypes.h>

#endif


#if DETECT_OS_ANDROID
#  define LOG_TAG "MESA"
#  include <unistd.h>
#  include <log/log.h>
#  include <cutils/properties.h>
#elif DETECT_OS_LINUX || DETECT_OS_CYGWIN || DETECT_OS_SOLARIS || DETECT_OS_HURD || DETECT_OS_MANAGARM
#  include <unistd.h>
#elif DETECT_OS_OPENBSD || DETECT_OS_FREEBSD
#  include <sys/resource.h>
#  include <sys/sysctl.h>
#elif DETECT_OS_APPLE || DETECT_OS_BSD
#  include <sys/sysctl.h>
#  if DETECT_OS_APPLE
#    include <mach/mach_host.h>
#    include <mach/vm_param.h>
#    include <mach/vm_statistics.h>
#   endif
#elif DETECT_OS_HAIKU
#  include <kernel/OS.h>
#elif DETECT_OS_WINDOWS
#  include <windows.h>
#elif DETECT_OS_FUCHSIA
#include <unistd.h>
#include <zircon/syscalls.h>
#else
#error unexpected platform in os_sysinfo.c
#endif


void
os_log_message(const char *message)
{
   /* If the GALLIUM_LOG_FILE environment variable is set to a valid filename,
    * write all messages to that file.
    */
   static FILE *fout = NULL;

   if (!fout) {
#if MESA_DEBUG
      /* one-time init */
      const char *filename = os_get_option("GALLIUM_LOG_FILE");
      if (filename) {
         if (strcmp(filename, "stdout") == 0) {
            fout = stdout;
         } else {
            const char *mode = "w";
            if (filename[0] == '+') {
               /* If the filename is prefixed with '+' then open the file for
                * appending instead of normal writing.
                */
               mode = "a";
            filename++; /* skip the '+' */
            }
            fout = fopen(filename, mode);
         }
      }
#endif
      if (!fout)
         fout = stderr;
   }

#if DETECT_OS_WINDOWS
   OutputDebugStringA(message);
#if !defined(_GAMING_XBOX)
   if(GetConsoleWindow() && !IsDebuggerPresent()) {
      fflush(stdout);
      fputs(message, fout);
      fflush(fout);
   }
   else if (fout != stderr) {
      fputs(message, fout);
      fflush(fout);
   }
#endif
#else /* !DETECT_OS_WINDOWS */
   fflush(stdout);
   fputs(message, fout);
   fflush(fout);
#  if DETECT_OS_ANDROID
   LOG_PRI(ANDROID_LOG_ERROR, LOG_TAG, "%s", message);
#  endif
#endif
}

#if DETECT_OS_ANDROID
#  include <ctype.h>
#  include "c11/threads.h"
#  include "u_atomic.h"

/**
 * In Android 26+ there is no restriction on the length of the name for a
 * property, replace the default max length with one large enough to support
 * all property names.
 */
#if ANDROID_API_LEVEL >= 26
#undef PROPERTY_KEY_MAX
#define PROPERTY_KEY_MAX 128
#endif /* ANDROID_API_LEVEL >= 26 */

/* Highest representable chunk index, chunk indices are formatted with
 * "%03d".
 */
#define OS_ANDROID_OPTION_MAX_CHUNKS 999

/* Upper bound on the length of an option value that is split over several
 * properties.
 */
#define OS_ANDROID_OPTION_MAX_VALUE 4096

/**
 * Report a problem with a split option value.
 *
 * Only the first problem is reported, since os_get_option() may be called
 * from many places and repeatedly. The flag is set before logging because
 * os_log_message() looks up an option itself, which must not recurse back
 * into here.
 */
static void
os_android_option_warn(const char *fmt, ...)
{
   static bool warned = false;
   char msg[256];
   va_list args;

   if (p_atomic_read_relaxed(&warned))
      return;
   p_atomic_set(&warned, true);

   va_start(args, fmt);
   vsnprintf(msg, sizeof(msg), fmt, args);
   va_end(args);
   os_log_message(msg);
}

/**
 * Get an option value from android's property system, as a fallback to
 * getenv() (which is generally less useful on android due to processes
 * typically being forked from the zygote.
 *
 * The option name used for getenv is translated into a property name
 * by:
 *
 *  1) convert to lowercase
 *  2) replace '_' with '.'
 *  3) replace "MESA_" or prepend with "mesa."
 *  4) look for "debug.mesa." prefix
 *  5) look for "vendor.mesa." prefix
 *  6) look for "mesa." prefix
 *
 * For example:
 *  - MESA_EXTENSION_OVERRIDE -> mesa.extension.override
 *  - GALLIUM_HUD -> mesa.gallium.hud
 *
 * A single property value is limited to PROPERTY_VALUE_MAX (92) bytes, which
 * is not enough for options taking a long configuration string, such as the
 * Mesa overlay and GalliumHUD configs. Such an option may be spread over a
 * series of numbered properties that are concatenated back together here:
 *
 *  - debug.mesa.vk.layer.mesa.overlay.config.001
 *  - debug.mesa.vk.layer.mesa.overlay.config.002
 *  - debug.mesa.vk.layer.mesa.overlay.config.003
 *
 * The properties must be numbered consecutively, starting at .001: the
 * sequence ends at the first index that is not set. If no numbered property
 * is set, the plain (non-split) property is used instead, so that existing
 * setups keep working unchanged.
 *
 */
static char *
os_get_android_option(const char *name)
{
   static thread_local char os_android_option_value[OS_ANDROID_OPTION_MAX_VALUE];
   char key[PROPERTY_KEY_MAX];
   char *p = key, *end = key + PROPERTY_KEY_MAX;
   /* add "mesa." prefix if necessary: */
   if (strstr(name, "MESA_") != name)
      p += strlcpy(p, "mesa.", end - p);
   p += strlcpy(p, name, end - p);
   for (int i = 0; key[i]; i++) {
      if (key[i] == '_') {
         key[i] = '.';
      } else {
         key[i] = tolower(key[i]);
      }
   }

   /* prefixes to search sorted by preference */
   const char *prefices[] = { "debug.", "vendor.", "" };
   for (int i = 0; i < ARRAY_SIZE(prefices); i++) {
      char full_key[PROPERTY_KEY_MAX];
      char chunk[PROPERTY_VALUE_MAX];
      size_t base_len;
      size_t len = 0;
      int n = 0;
      bool truncated = false;

      strlcpy(full_key, prefices[i], sizeof(full_key));
      strlcat(full_key, key, sizeof(full_key));
      base_len = strlen(full_key);
      if (base_len >= sizeof(full_key))
         continue; /* the name doesn't even fit, nothing left to look up */

      /* ".001" and ".999" have the same length, so a single check up front
       * tells whether every chunk name will fit. If it doesn't, the split
       * lookup is skipped silently as only the plain property can be read.
       */
      if (base_len + strlen(".001") < sizeof(full_key)) {
         for (n = 1; n <= OS_ANDROID_OPTION_MAX_CHUNKS; n++) {
            int chunk_len;

            snprintf(full_key + base_len, sizeof(full_key) - base_len,
                     ".%03d", n);
            chunk_len = property_get(full_key, chunk, NULL);
            if (chunk_len <= 0)
               break; /* end of the sequence */

            if (len + chunk_len + 1 > sizeof(os_android_option_value)) {
               truncated = true;
               break;
            }
            memcpy(os_android_option_value + len, chunk, chunk_len);
            len += chunk_len;
            os_android_option_value[len] = '\0';
         }
      }

      if (len > 0) {
         if (truncated) {
            os_android_option_warn("os_get_option: split value of '%s' is "
                                   "longer than %d bytes, truncating", name,
                                   OS_ANDROID_OPTION_MAX_VALUE - 1);
         } else if (n < OS_ANDROID_OPTION_MAX_CHUNKS) {
            /* One extra probe: a chunk existing past the first index that
             * isn't set means the sequence has a hole, which would otherwise
             * silently truncate the value.
             */
            snprintf(full_key + base_len, sizeof(full_key) - base_len,
                     ".%03d", n + 1);
            if (property_get(full_key, chunk, NULL) > 0) {
               snprintf(full_key + base_len, sizeof(full_key) - base_len,
                        ".%03d", n);
               os_android_option_warn("os_get_option: '%s' is not set, the "
                                      "remaining chunks of '%s' are ignored",
                                      full_key, name);
            }
         }
         return os_android_option_value;
      }

      /* No split value, fall back to the plain property.
       *
       * Read into a local rather than straight into the returned buffer:
       * property_get() writes value[0] = 0 when the property is missing, so
       * passing the shared buffer here would truncate a value that a previous
       * call already handed out and that the caller may still be holding.
       * os_get_option() returns this buffer directly, so callers such as
       * hud_create() keep the pointer across several further option reads.
       */
      char plain_value[PROPERTY_VALUE_MAX];
      full_key[base_len] = '\0';
      if (property_get(full_key, plain_value, NULL) > 0) {
         strlcpy(os_android_option_value, plain_value,
                 sizeof(os_android_option_value));
         return os_android_option_value;
      }
   }
   return NULL;
}
#endif

#if DETECT_OS_WINDOWS

/* getenv doesn't necessarily reflect changes to the environment
 * that have been made during the process lifetime, if either the
 * setter uses a different CRT (e.g. due to static linking) or the
 * setter used the Win32 API directly. */
static const char *
os_get_option_internal(const char *name, UNUSED bool use_secure_getenv)
{
   static thread_local char value[_MAX_ENV];
   DWORD size = GetEnvironmentVariableA(name, value, _MAX_ENV);
   return (size > 0 && size < _MAX_ENV) ? value : NULL;
}

#else /* !DETECT_OS_WINDOWS */

static const char *
os_get_option_internal(const char *name, bool use_secure_getenv)
{
   const char *opt;
   if (use_secure_getenv) {
#ifdef HAVE_SECURE_GETENV
      opt = secure_getenv(name);
#else
      opt = getenv(name);
#endif
   } else {
      opt = getenv(name);
   }
#if DETECT_OS_ANDROID
   if (!opt) {
      opt = os_get_android_option(name);
   }
#endif
   return opt;
}

#endif /* DETECT_OS_WINDOWS */

const char *
os_get_option(const char *name)
{
   return os_get_option_internal(name, false);
}

char *
os_get_option_dup(const char *name)
{
   const char *opt = os_get_option_internal(name, false);
   if (opt) {
      return strdup(opt);
   }
   return NULL;
}

const char *
os_get_option_secure(const char *name)
{
   return os_get_option_internal(name, true);
}

char *
os_get_option_secure_dup(const char *name)
{
   const char *opt = os_get_option_internal(name, true);
   if (opt) {
      return strdup(opt);
   }
   return NULL;
}

static struct hash_table *options_tbl;
static bool options_tbl_exited = false;
static simple_mtx_t options_tbl_mtx = SIMPLE_MTX_INITIALIZER;

/**
 * NOTE: The strings that allocated with ralloc_strdup(options_tbl, ...)
 * are freed by _mesa_hash_table_destroy automatically
 */
static void
options_tbl_fini(void)
{
   simple_mtx_lock(&options_tbl_mtx);
   _mesa_hash_table_destroy(options_tbl, NULL);
   options_tbl = NULL;
   options_tbl_exited = true;
   simple_mtx_unlock(&options_tbl_mtx);
}

const char *
os_get_option_cached(const char *name)
{
   const char *opt = NULL;
   simple_mtx_lock(&options_tbl_mtx);
   if (options_tbl_exited) {
      opt = os_get_option(name);
      goto exit_mutex;
   }

   if (!options_tbl) {
      options_tbl = _mesa_hash_table_create(NULL, _mesa_hash_string,
            _mesa_key_string_equal);
      if (options_tbl == NULL) {
         goto exit_mutex;
      }
      atexit(options_tbl_fini);
   }
   struct hash_entry *entry = _mesa_hash_table_search(options_tbl, name);
   if (entry) {
      opt = entry->data;
      goto exit_mutex;
   }

   char *name_dup = ralloc_strdup(options_tbl, name);
   if (name_dup == NULL) {
      goto exit_mutex;
   }
   opt = ralloc_strdup(options_tbl, os_get_option(name));
   _mesa_hash_table_insert(options_tbl, name_dup, (void *)opt);
exit_mutex:
   simple_mtx_unlock(&options_tbl_mtx);
   return opt;
}

void
os_set_option(const char *name, const char *value, bool override)
{
   if (override == false) {
      if (os_get_option(name)) {
         return;
      }
   }
#if DETECT_OS_WINDOWS
   SetEnvironmentVariableA(name, value);
#else
   if (value == NULL) {
      unsetenv(name);
   } else {
      setenv(name, value, 1);
   }
#endif
}

/**
 * Return the size of the total physical memory.
 * \param size returns the size of the total physical memory
 * \return true for success, or false on failure
 */
bool
os_get_total_physical_memory(uint64_t *size)
{
#if HAVE_SYSCONF
   const long phys_pages = sysconf(_SC_PHYS_PAGES);
   const long page_size = sysconf(_SC_PAGESIZE);

   if (phys_pages <= 0 || page_size <= 0)
      return false;

   *size = (uint64_t)phys_pages * (uint64_t)page_size;
   return true;
#elif DETECT_OS_APPLE || DETECT_OS_BSD
   size_t len = sizeof(*size);
   int mib[2];

   mib[0] = CTL_HW;
#if DETECT_OS_APPLE
   mib[1] = HW_MEMSIZE;
#elif DETECT_OS_NETBSD || DETECT_OS_OPENBSD
   mib[1] = HW_PHYSMEM64;
#elif DETECT_OS_FREEBSD
   mib[1] = HW_REALMEM;
#elif DETECT_OS_DRAGONFLY
   mib[1] = HW_PHYSMEM;
#else
#error Unsupported *BSD
#endif

   return (sysctl(mib, 2, size, &len, NULL, 0) == 0);
#elif DETECT_OS_HAIKU
   system_info info;
   status_t ret;

   ret = get_system_info(&info);
   if (ret != B_OK || info.max_pages <= 0)
      return false;

   *size = (uint64_t)info.max_pages * (uint64_t)B_PAGE_SIZE;
   return true;
#elif DETECT_OS_WINDOWS
   MEMORYSTATUSEX status;
   BOOL ret;

   status.dwLength = sizeof(status);
   ret = GlobalMemoryStatusEx(&status);
   *size = status.ullTotalPhys;
   return (ret == true);
#elif DETECT_OS_FUCHSIA
   *size = zx_system_get_physmem();
   return true;
#else
#error unexpected platform in os_misc.c
   return false;
#endif
}

bool
os_get_available_system_memory(uint64_t *size)
{
#if DETECT_OS_LINUX
   char *meminfo = os_read_file("/proc/meminfo", NULL);
   if (!meminfo)
      return false;

   char *str = strstr(meminfo, "MemAvailable:");
   if (!str) {
      free(meminfo);
      return false;
   }

   uint64_t kb_mem_available;
   if (sscanf(str, "MemAvailable: %" PRIu64, &kb_mem_available) == 1) {
      free(meminfo);
      *size = kb_mem_available << 10;
      return true;
   }

   free(meminfo);
   return false;
#elif DETECT_OS_OPENBSD || DETECT_OS_FREEBSD
   struct rlimit rl;
#if DETECT_OS_OPENBSD
   int mib[] = { CTL_HW, HW_USERMEM64 };
#elif DETECT_OS_FREEBSD
   int mib[] = { CTL_HW, HW_USERMEM };
#endif
   int64_t mem_available;
   size_t len = sizeof(mem_available);

   /* physmem - wired */
   if (sysctl(mib, 2, &mem_available, &len, NULL, 0) == -1)
      return false;

   /* static login.conf limit */
   if (getrlimit(RLIMIT_DATA, &rl) == -1)
      return false;

   *size = MIN2(mem_available, rl.rlim_cur);
   return true;
#elif DETECT_OS_WINDOWS
   MEMORYSTATUSEX status;
   BOOL ret;

   status.dwLength = sizeof(status);
   ret = GlobalMemoryStatusEx(&status);
   *size = status.ullAvailPhys;
   return (ret == true);
#elif DETECT_OS_APPLE
   vm_statistics64_data_t vm_stats;
   mach_msg_type_number_t count = HOST_VM_INFO64_COUNT;
   if (host_statistics64(mach_host_self(), HOST_VM_INFO,
         (host_info64_t)&vm_stats, &count) != KERN_SUCCESS) {
      return false;
   }

   *size = ((uint64_t)vm_stats.free_count + (uint64_t)vm_stats.inactive_count) * PAGE_SIZE;
   return true;
#else
   return false;
#endif
}

/**
 * Return the size of a page
 * \param size returns the size of a page
 * \return true for success, or false on failure
 */
bool
os_get_page_size(uint64_t *size)
{
#if HAVE_SYSCONF
   const long page_size = sysconf(_SC_PAGESIZE);

   if (page_size <= 0)
      return false;

   *size = (uint64_t)page_size;
   return true;
#elif DETECT_OS_HAIKU
   *size = (uint64_t)B_PAGE_SIZE;
   return true;
#elif DETECT_OS_WINDOWS
   SYSTEM_INFO SysInfo;

   GetSystemInfo(&SysInfo);
   *size = SysInfo.dwPageSize;
   return true;
#elif DETECT_OS_APPLE
   *size = PAGE_SIZE;
   return true;
#else
#error unexpected platform in os_sysinfo.c
   return false;
#endif
}
