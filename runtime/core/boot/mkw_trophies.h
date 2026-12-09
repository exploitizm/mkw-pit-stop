// Mario Kart World's trophies (mkw_trophies.c): the catalogue for runtime/trophies and the events that drive it.
// Every hook is an atomic or two when trophies are on and a single load when they are off.
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

void mkw_trophies_start(void);      // boot.c: MKW_TROPHIES (1, 0 or probe)
void mkw_trophies_shutdown(void);   // plat_exit: the last progress written
// race_scene.c, at the start of a sequence node: a race began (time_trial: in time trial), ended at its finish
// (ChatUIReady, not a quit), or free roam began
void mkw_trophies_race_start(int time_trial);
void mkw_trophies_race_finish(void);
void mkw_trophies_free_roam(void);
void mkw_trophies_scene_left(void);   // a race or free roam left by any node: free roam counts only if it lasted
void mkw_trophies_file_opened(const char *path);   // fs_host.c: every file the game opens (the mode, a cup's end)
void mkw_trophies_pit_stop(void);                  // pit_stop.cpp: Pit Stop opened

#ifdef __cplusplus
}
#endif
