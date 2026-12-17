// SPDX-License-Identifier: GPL-2.0-or-later
// CFBundleExecutable of a nps5 title bundle. Reads Contents/Resources/launch.env (KEY=VALUE lines;
// ${CONTENTS} ${SUPPORT} ${HOME} are expanded), creates the per-title directories, points stdout/stderr at
// logs/last.log, makes run/ the working directory and execs Contents/MacOS/nps5-title.
// Variables already in the environment win (open --env K=V, tests, a shell). Optional launch hook: see run_hook.
#include <errno.h>
#include <libgen.h>
#include <mach-o/dyld.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/wait.h>

#include "imgmount.h"

static void mkdir_p(const char *path) {
  char tmp[2048];
  snprintf(tmp, sizeof tmp, "%s", path);
  for (char *p = tmp + 1; *p; p++)
    if (*p == '/') { *p = 0; mkdir(tmp, 0755); *p = '/'; }
  mkdir(tmp, 0755);
}

static void expand(char *out, size_t cap, const char *in, const char *contents, const char *support) {
  const char *home = getenv("HOME");
  size_t n = 0;
  while (*in && n + 1 < cap) {
    const char *rep = NULL; size_t skip = 0;
    if (!strncmp(in, "${CONTENTS}", 11)) { rep = contents; skip = 11; }
    else if (!strncmp(in, "${SUPPORT}", 10)) { rep = support; skip = 10; }
    else if (!strncmp(in, "${HOME}", 7)) { rep = home ? home : ""; skip = 7; }
    if (rep) { size_t l = strlen(rep); if (n + l + 1 >= cap) break; memcpy(out + n, rep, l); n += l; in += skip; }
    else out[n++] = *in++;
  }
  out[n] = 0;
}

// NPS5_LAUNCH_HOOK=<program> (expanded launch.env word): run before the title starts when any path of NPS5_HOOK_NEED
// (colon separated, expanded) is missing, e.g. a game package that moved. The program prints KEY=VALUE lines on stdout;
// NPS5_* and PS4_APP_DIR words among them replace the environment. A non-zero exit ends the launch with that code.
static int run_hook(void) {
    const char *hook = getenv("NPS5_LAUNCH_HOOK"), *need = getenv("NPS5_HOOK_NEED");
    if (!hook || !*hook) return 0;
    if (need && *need) {
        char buf[4096];
        snprintf(buf, sizeof buf, "%s", need);
        int missing = 0;
        for (char *save = NULL, *tok = strtok_r(buf, ":", &save); tok; tok = strtok_r(NULL, ":", &save))
            if (access(tok, F_OK)) missing = 1;
        if (!missing) return 0;
    }
    int pfd[2];
    if (access(hook, X_OK) || pipe(pfd)) {
        fprintf(stderr, "nps5: launch hook %s is not runnable: %s\n", hook, strerror(errno));
        return 79;
    }
    pid_t pid = fork();
    if (pid < 0) return 79;
    if (!pid) {
        dup2(pfd[1], 1);
        close(pfd[0]);
        close(pfd[1]);
        execl(hook, hook, (char *)NULL);
        _exit(127);
    }
    close(pfd[1]);
    static char out[65536];
    size_t n = 0;
    ssize_t r;
    while (n < sizeof out - 1 && (r = read(pfd[0], out + n, sizeof out - 1 - n)) > 0)
        n += (size_t)r;
    close(pfd[0]);
    out[n] = 0;
    int st = 0;
    waitpid(pid, &st, 0);
    if (!WIFEXITED(st) || WEXITSTATUS(st)) return WIFEXITED(st) ? WEXITSTATUS(st) : 79;
    for (char *save = NULL, *ln = strtok_r(out, "\n", &save); ln; ln = strtok_r(NULL, "\n", &save)) {
        char *eq = strchr(ln, '=');
        if (!eq) continue;
        *eq = 0;
        if (!strncmp(ln, "NPS5_", 5) || !strcmp(ln, "PS4_APP_DIR")) setenv(ln, eq + 1, 1);
    }
    return 0;
}

int main(int argc, char **argv) {
  char exe[2048], real[2048];
  uint32_t sz = sizeof exe;
  if (_NSGetExecutablePath(exe, &sz) || !realpath(exe, real)) return 70;
  char d1[2048], contents[2048];
  snprintf(d1, sizeof d1, "%s", real);
  snprintf(contents, sizeof contents, "%s", dirname(dirname(d1)));  // .../X.app/Contents

  char envf[2200];
  snprintf(envf, sizeof envf, "%s/Resources/launch.env", contents);
  FILE *f = fopen(envf, "r");
  if (!f) { fprintf(stderr, "nps5: cannot read %s: %s\n", envf, strerror(errno)); return 71; }
  enum { MAX_ENV_LINES = 1024 };
  static char lines[MAX_ENV_LINES][1536];
  int nl = 0;
  while (fgets(lines[nl < MAX_ENV_LINES ? nl : 0], sizeof lines[0], f)) {
      char *cur = lines[nl < MAX_ENV_LINES ? nl : 0];
      size_t l = strlen(cur);
      if (l && cur[l - 1] != '\n' && !feof(f)) {
          fprintf(stderr, "nps5: %s: a line is longer than %zu bytes; refusing to drop env settings\n", envf,
                  sizeof lines[0] - 1);
          return 74;
      }
      while (l && (cur[l - 1] == '\n' || cur[l - 1] == '\r'))
          cur[--l] = 0;
      if (l && cur[0] != '#' && strchr(cur, '=')) {
          if (nl >= MAX_ENV_LINES) {
              fprintf(stderr, "nps5: %s has more than %d settings; refusing to silently drop some\n", envf,
                      MAX_ENV_LINES);
              return 75;
          }
          nl++;
      }
  }
  fclose(f);

  const char *id = NULL;
  for (int i = 0; i < nl; i++) if (!strncmp(lines[i], "NPS5_TITLE_ID=", 14)) id = lines[i] + 14;
  if (!id) { fprintf(stderr, "nps5: launch.env has no NPS5_TITLE_ID\n"); return 72; }
  char support[2048];
  const char *nhome = getenv("NPS5_HOME");
  if (nhome && *nhome) snprintf(support, sizeof support, "%s/%s", nhome, id);
  else snprintf(support, sizeof support, "%s/Library/Application Support/nativeps5/%s", getenv("HOME") ? getenv("HOME") : "/tmp", id);
  // an NPS5_HOME on exFAT/FAT/NTFS/SMB keeps the title directory in <NPS5_HOME>/nps5-<id>.sparsebundle (titleimage.go):
  // mount it and keep saves, caches and logs inside it, not on the drive itself. LaunchServices (Finder, open, NPS5
  // Launcher) drops NPS5_HOME, so the build also writes that home into launch.env as NPS5_IMAGE_HOME.
  const char *ihome = NULL;
  for (int i = 0; i < nl; i++)
      if (!strncmp(lines[i], "NPS5_IMAGE_HOME=", 16)) ihome = lines[i] + 16;
  const char *imghome = (nhome && *nhome) ? nhome : (ihome && *ihome ? ihome : NULL);
  if (imghome && nps5_image_on() && (imghome == ihome || nps5_foreign_fs(imghome))) {
      char image[2300], mnt[2048], msg[4096];
      snprintf(image, sizeof image, "%s/nps5-%s.sparsebundle", imghome, id);
      if (!access(image, F_OK)) {
          if (nps5_attach(image, mnt, sizeof mnt)) {
              snprintf(msg, sizeof msg,
                       "Could not mount the disk image %s that holds this game's data. Open it in Finder (or run "
                       "hdiutil attach on it) and try again.",
                       image);
              return nps5_fail(76, msg);
          }
          snprintf(support, sizeof support, "%s/%s", mnt, id);
      } else if (imghome == ihome) {
          snprintf(msg, sizeof msg,
                   "The disk image %s that holds this game's saves and caches is missing. Connect the drive it is on "
                   "and try again.",
                   image);
          return nps5_fail(77, msg);
      }
  }

  char logs[2200], run[2200], log[2300], prev[2300];
  snprintf(logs, sizeof logs, "%s/logs", support);
  snprintf(run, sizeof run, "%s/run", support);
  mkdir_p(logs); mkdir_p(run);
  setenv("NPS5_SUPPORT_DIR", support, 0);
  setenv("NPS5_LAUNCHER", "1", 1); // the title's start guard (core/nps5_buildguard.c) shows a refusal in a dialog
  for (int i = 0; i < nl; i++) {
    char *eq = strchr(lines[i], '='); *eq = 0;
    char val[2048];
    expand(val, sizeof val, eq + 1, contents, support);
    if (!strcmp(lines[i], "NPS5_MKDIR")) { mkdir_p(val); continue; }
    setenv(lines[i], val, 0);
  }
  snprintf(log, sizeof log, "%s/last.log", logs);
  snprintf(prev, sizeof prev, "%s/previous.log", logs);
  rename(log, prev);
  int fd = open(log, O_WRONLY | O_CREAT | O_TRUNC, 0644);
  if (fd >= 0) { dup2(fd, 1); dup2(fd, 2); if (fd > 2) close(fd); }
  int nul = open("/dev/null", O_RDONLY); if (nul >= 0) { dup2(nul, 0); if (nul > 2) close(nul); }
  if (chdir(run)) fprintf(stderr, "nps5: chdir %s: %s\n", run, strerror(errno));
  int hook_rc = run_hook();
  if (hook_rc) {
      fprintf(stderr, "nps5: the launch hook ended the start (exit %d)\n", hook_rc);
      return hook_rc;
  }
  const char *dump = getenv("NPS5_APP0_DIR");
  if (!dump || !*dump) dump = getenv("PS4_APP_DIR");
  if (dump && access(dump, R_OK)) fprintf(stderr, "nps5: WARNING: the game dump %s is not readable (moved or unmounted?)\n", dump);

  char title[2300];
  snprintf(title, sizeof title, "%s/MacOS/nps5-title", contents);
  argv[0] = title;
  execv(title, argv);
  fprintf(stderr, "nps5: exec %s: %s\n", title, strerror(errno));
  return 73;
}
