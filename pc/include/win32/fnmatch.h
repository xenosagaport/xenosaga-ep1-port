/* PC port, Windows: * and ? only, which is all a memory card path uses. */
#ifndef PC_WIN32_FNMATCH_H
#define PC_WIN32_FNMATCH_H

#define FNM_NOMATCH 1
int fnmatch(const char *pattern, const char *name, int flags);

#endif
