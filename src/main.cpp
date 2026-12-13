// texswap_dobby (needs Dobby: https://github.com/jmpews/Dobby, link libdobby.a): swaps a live Texture2D inside an IL2CPP Unity game with a PNG.
// Build as libtexswap.so (arm64), load with: patchelf --add-needed libtexswap.so lib/arm64-v8a/libmain.so
//
// Files (in /sdcard/Android/data/<package>/files/):
//   ded_3652_10.png  the replacement picture (name before the last _ is the texture name)
//   change.txt       create it to apply the swap now (deleted after use)
//   (default)        applies automatically every 5 s to every new matching texture
//   noauto.txt       create it to turn the automatic swap off
//   texswap.log      what happened
//
// UNTESTED on a real device. Texture must be readable, same size is not required.
#include <dlfcn.h>
#include <sys/prctl.h>
#include <time.h>
#include "dobby.h"
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include <pthread.h>
#include <string>
#include <vector>
#include <set>

#define TEX_NAME "ded_3652"
#define PNG_FILE "ded_3652_10.png"

typedef void* H;
static H (*il2cpp_domain_get)();
static H (*il2cpp_thread_attach)(H);
static H* (*il2cpp_domain_get_assemblies)(H, size_t*);
static H (*il2cpp_assembly_get_image)(H);
static H (*il2cpp_class_from_name)(H, const char*, const char*);
static H (*il2cpp_class_get_method_from_name)(H, const char*, int);
static H (*il2cpp_class_get_type)(H);
static H (*il2cpp_type_get_object)(H);
static H (*il2cpp_runtime_invoke)(H, void*, void**, H*);
static H (*rinvoke)(H, void*, void**, H*);  // original, never goes through our hook
static H (*il2cpp_array_new)(H, size_t);
static H (*il2cpp_get_corlib)();
static const char* (*il2cpp_image_get_name)(H);

static std::string g_dir, g_log;

static void logf(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
static void logf(const char* fmt, ...) {
  FILE* f = fopen(g_log.c_str(), "a");
  if (!f) return;
  va_list ap;
  va_start(ap, fmt);
  vfprintf(f, fmt, ap);
  va_end(ap);
  fputc('\n', f);
  fclose(f);
}

static bool exists(const std::string& n) { return access((g_dir + "/" + n).c_str(), F_OK) == 0; }

static H findImage(const char* want) {
  size_t n = 0;
  H* as = il2cpp_domain_get_assemblies(il2cpp_domain_get(), &n);
  for (size_t i = 0; i < n; i++) {
    H img = il2cpp_assembly_get_image(as[i]);
    if (img && !strcmp(il2cpp_image_get_name(img), want)) return img;
  }
  return nullptr;
}

// Il2CppString: 16 byte object header, int32 length, then UTF-16 chars.
static std::string str(H s) {
  if (!s) return "";
  int32_t len = *(int32_t*)((char*)s + 16);
  const uint16_t* c = (const uint16_t*)((char*)s + 20);
  std::string r;
  for (int i = 0; i < len; i++) r += c[i] < 128 ? (char)c[i] : '?';
  return r;
}

static std::set<void*> g_done;

static int applyOnce(bool onlyNew) {
  FILE* f = fopen((g_dir + "/" PNG_FILE).c_str(), "rb");
  if (!f) { logf("cannot open %s/%s", g_dir.c_str(), PNG_FILE); return -1; }
  std::vector<unsigned char> png;
  unsigned char tmp[65536];
  size_t k;
  while ((k = fread(tmp, 1, sizeof tmp, f)) > 0) png.insert(png.end(), tmp, tmp + k);
  fclose(f);

  H core = findImage("UnityEngine.CoreModule.dll");
  H imgconv = findImage("UnityEngine.ImageConversionModule.dll");
  if (!core || !imgconv) { logf("Unity modules not loaded yet"); return -1; }
  H texCls = il2cpp_class_from_name(core, "UnityEngine", "Texture2D");
  H resCls = il2cpp_class_from_name(core, "UnityEngine", "Resources");
  H objCls = il2cpp_class_from_name(core, "UnityEngine", "Object");
  H icCls = il2cpp_class_from_name(imgconv, "UnityEngine", "ImageConversion");
  H byteCls = il2cpp_class_from_name(il2cpp_get_corlib(), "System", "Byte");
  if (!texCls || !resCls || !objCls || !icCls || !byteCls) { logf("class lookup failed"); return -1; }
  H find = il2cpp_class_get_method_from_name(resCls, "FindObjectsOfTypeAll", 1);
  H getName = il2cpp_class_get_method_from_name(objCls, "get_name", 0);
  H load = il2cpp_class_get_method_from_name(icCls, "LoadImage", 3);
  if (!find || !getName || !load) { logf("method lookup failed (find=%p name=%p load=%p)", find, getName, load); return -1; }

  void* targs[1] = {il2cpp_type_get_object(il2cpp_class_get_type(texCls))};
  H exc = nullptr;
  H arr = rinvoke(find, nullptr, targs, &exc);
  if (exc || !arr) { logf("FindObjectsOfTypeAll failed"); return -1; }
  // Il2CppArray: header 16, bounds ptr 8, max_length 8, data at 32.
  uint64_t cnt = *(uint64_t*)((char*)arr + 24);
  H* items = (H*)((char*)arr + 32);

  int changed = 0;
  for (uint64_t i = 0; i < cnt; i++) {
    H t = items[i];
    exc = nullptr;
    std::string nm = str(rinvoke(getName, t, nullptr, &exc));
    if (exc || nm != TEX_NAME) continue;
    if (onlyNew && g_done.count(t)) continue;
    H bytes = il2cpp_array_new(byteCls, png.size());
    memcpy((char*)bytes + 32, png.data(), png.size());
    bool mark = false;
    void* a[3] = {t, bytes, &mark};
    exc = nullptr;
    H r = rinvoke(load, nullptr, a, &exc);
    bool ok = r && *(bool*)((char*)r + 16);
    logf("texture %p '%s': LoadImage %s%s", t, nm.c_str(), ok ? "OK" : "returned false", exc ? " (exception)" : "");
    if (ok) { g_done.insert(t); changed++; }
  }
  logf("checked %llu textures, replaced %d", (unsigned long long)cnt, changed);
  return changed;
}

static H hookInvoke(H m, void* o, void** p, H* e) {
  static thread_local bool busy = false;
  static time_t last = 0;
  if (!busy && rinvoke) {
    char nm[32] = {0};
    prctl(PR_GET_NAME, nm);
    time_t now = time(nullptr);
    if (!strcmp(nm, "UnityMain") && now - last >= 5 && !exists("noauto.txt")) {
      last = now;
      busy = true;
      if (exists("change.txt")) { unlink((g_dir + "/change.txt").c_str()); g_done.clear(); }
      applyOnce(true);
      busy = false;
    }
  }
  return rinvoke(m, o, p, e);
}

static void* worker(void*) {
  char pkg[256] = {0};
  FILE* c = fopen("/proc/self/cmdline", "r");
  if (c) { fread(pkg, 1, sizeof pkg - 1, c); fclose(c); }
  g_dir = std::string("/sdcard/Android/data/") + pkg + "/files";
  g_log = g_dir + "/texswap.log";
  mkdir(("/sdcard/Android/data/" + std::string(pkg)).c_str(), 0771);
  mkdir(g_dir.c_str(), 0771);
  logf("texswap_dobby started for %s", pkg);
  void* lib = nullptr;
  for (int i = 0; i < 600 && !lib; i++) {
    lib = dlopen("libil2cpp.so", RTLD_NOLOAD | RTLD_NOW);
    if (!lib) sleep(1);
  }
  if (!lib) { logf("libil2cpp.so never loaded"); return nullptr; }
#define L(n) do { *(void**)&n = dlsym(lib, #n); if (!n) { logf("missing " #n); return nullptr; } } while (0)
  L(il2cpp_domain_get); L(il2cpp_thread_attach); L(il2cpp_domain_get_assemblies);
  L(il2cpp_assembly_get_image); L(il2cpp_class_from_name); L(il2cpp_class_get_method_from_name);
  L(il2cpp_class_get_type); L(il2cpp_type_get_object); L(il2cpp_runtime_invoke);
  L(il2cpp_array_new); L(il2cpp_get_corlib); L(il2cpp_image_get_name);
  for (int i = 0; i < 120 && !il2cpp_domain_get(); i++) sleep(1);
  int r = DobbyHook((void*)il2cpp_runtime_invoke, (void*)hookInvoke, (void**)&rinvoke);
  logf("DobbyHook il2cpp_runtime_invoke -> %d", r);
  return nullptr;
}

__attribute__((constructor)) static void init() {
  pthread_t t;
  pthread_create(&t, nullptr, worker, nullptr);
  pthread_detach(t);
}
