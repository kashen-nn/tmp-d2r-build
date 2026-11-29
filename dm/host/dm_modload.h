// dm_modload.h — 用户 mod 覆盖层：启动时把 Documents/Mods 的散文件现算成 CASC 覆盖层
// User mod overlay: at boot, loose files in Documents/Mods are converted on device into a CASC overlay layer
#ifndef DM_MODLOAD_H
#define DM_MODLOAD_H

#ifdef __cplusplus
extern "C" {
#endif

// base_dir = 含 data/.build.config 与 vfs-1/vfs-root 所在数据档的目录：设备上是包内覆盖层（玩家资源夹只有
// 数据档、没有 .build.config），构建/测试时也可以是完整 RomFS。扫描 mods_dir 收集 mod 文件（布局约定见
// dm_modload.c），对最终清单算指纹与 out_dir/fingerprint.txt 比对：
// 一致且 out_dir/data/.build.config 在 → 缓存命中，直接返回 out_dir；否则重建到临时目录、成功后换入 out_dir 并写指纹。
// 返回 malloc 的 out_dir 副本（调用方 free）；无 mod / 任何失败返回 NULL，原因走 logfn（logfn 可为 NULL），绝不 abort。
// Scans mods_dir for mod files (layout documented in dm_modload.c) and fingerprints the resulting list against
// out_dir/fingerprint.txt: on a match with a complete cached layer, returns out_dir at once; otherwise rebuilds
// into a temporary directory and swaps it into out_dir on success, writing the fingerprint there.
// Returns a malloc'd copy of out_dir (caller frees); NULL when there are no mods or on any failure — the reason
// is reported through logfn (which may be NULL) and boot is never aborted.
// romfs_dir = 玩家资源夹（DM_ROMFS）：只用来避让数据档名——新档的 (chunk, archive) 不能与资源夹
// data/ 里的原版档重名（重名会让原版文件读成乱码，见 dm_modload.c 的 scan_used_locations 注）。
// 可为 NULL（不避让）。romfs_dir is the player's RomFS folder (DM_ROMFS): used only to avoid archive
// names — the new archive's (chunk, archive) must not collide with a stock archive in its data/
// (a collision garbles stock files; see scan_used_locations in dm_modload.c). May be NULL.
char *dm_mod_overlay_build(const char *base_dir, const char *romfs_dir, const char *mods_dir,
                           const char *out_dir, void (*logfn)(const char *msg));

#ifdef __cplusplus
}
#endif

#endif /* DM_MODLOAD_H */
