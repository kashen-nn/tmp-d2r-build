// ModLoaderTest.c — LC 注入链路测试 dylib（不带任何 mod 内容）
// 验证三件事：
//   1) LC 的 TweakLoader 会加载这个 dylib（构造函数写标记文件）
//   2) ElleKit/MSHookFunction 在来宾进程里可用（dlsym 找得到）
//   3) 能拦住宿主 boot_prepare 的 setenv("DM_ROMFS_OVERLAY", …, 1)：
//      宿主是覆盖写，构造函数里直接 setenv 会被它冲掉，所以必须走 hook，
//      把测试覆盖层目录拼到最前面再放行。之后宿主所有 getenv 读到的都是拼好的值。
// 标记文件：<HOME>/Documents/modloader_test.log（追加写）
// 测试覆盖层：<HOME>/Documents/ModTestOverlay/（空目录，宿主逐层 access 找不到就跳过，无副作用）
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <time.h>
#include <dlfcn.h>
#include <sys/stat.h>
#include <unistd.h>

typedef void (*MSHookFunction_t)(void *symbol, void *replace, void **result);
static int (*orig_setenv)(const char *name, const char *value, int overwrite);

static void logline(const char *msg) {
    const char *home = getenv("HOME");
    char path[1024];
    if (home) snprintf(path, sizeof path, "%s/Documents/modloader_test.log", home);
    else snprintf(path, sizeof path, "/tmp/modloader_test.log");
    FILE *f = fopen(path, "a");
    if (!f) return;
    time_t t = time(NULL);
    struct tm tmv; localtime_r(&t, &tmv);
    char ts[32]; strftime(ts, sizeof ts, "%F %T", &tmv);
    fprintf(f, "[%s] %s\n", ts, msg);
    fclose(f);
}

static int hooked_setenv(const char *name, const char *value, int overwrite) {
    if (name && value && !strcmp(name, "DM_ROMFS_OVERLAY") && !strstr(value, "ModTestOverlay")) {
        const char *home = getenv("HOME");
        if (home) {
            char layer[1024], nv[4096], buf[4600];
            snprintf(layer, sizeof layer, "%s/Documents/ModTestOverlay", home);
            mkdir(layer, 0755);
            snprintf(nv, sizeof nv, "%s:%s", layer, value);
            snprintf(buf, sizeof buf, "hook setenv: DM_ROMFS_OVERLAY 前置测试层 -> %s", nv);
            logline(buf);
            return orig_setenv(name, nv, overwrite);
        }
    }
    return orig_setenv(name, value, overwrite);
}

__attribute__((constructor))
static void modloader_test_init(void) {
    logline("ctor: ModLoaderTest 已被加载");
    const char *ov = getenv("DM_ROMFS_OVERLAY");
    char buf[1200];
    snprintf(buf, sizeof buf, "ctor: 此刻 DM_ROMFS_OVERLAY=%s", ov ? ov : "(空)");
    logline(buf);

    void *hook = dlsym(RTLD_DEFAULT, "MSHookFunction");
    if (!hook) {
        // ElleKit 的符号可能只在 CydiaSubstrate 镜像里，退一步按名找镜像再取
        void *h = dlopen("@rpath/CydiaSubstrate.framework/CydiaSubstrate", RTLD_NOW);
        if (h) hook = dlsym(h, "MSHookFunction");
    }
    if (!hook) { logline("hook: 没找到 MSHookFunction，setenv 拦截未装（链路只验到加载）"); return; }
    ((MSHookFunction_t)hook)((void *)setenv, (void *)hooked_setenv, (void **)&orig_setenv);
    if (orig_setenv) logline("hook: setenv 拦截已装好");
    else logline("hook: MSHookFunction 调用后 orig 为空，拦截可能未生效");
}
