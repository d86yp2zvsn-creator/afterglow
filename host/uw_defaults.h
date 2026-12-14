/* Resolves the ultrawide mode once, so the menu row and every reader agree. */
#ifndef UW_DEFAULTS_H
#define UW_DEFAULTS_H

#ifdef _WIN32
#define HOS_UW_API __declspec(dllexport)   /* the menu is a DLL and asks these: export them from the exe */
#else
#define HOS_UW_API   /* (linux: the exe's link line exports hos_uw_*, see scripts/build.py) */
#endif

/* The ini's ultrawide= as a row value (-1 Auto, 0 Off, 1 Wide UI, 2 16:9 UI), options_version rules applied. */
HOS_UW_API int hos_uw_ini_mode(void);

/* The mode the port will run (0..2): Auto resolved, a 1 without HOS_UW_MODE1 running as 2. */
HOS_UW_API int hos_uw_effective_mode(void);

/* Fills in the knobs the resolved mode needs, for the variables the environment does not set. */
void hos_uw_defaults_apply(void);

#endif /* UW_DEFAULTS_H */
