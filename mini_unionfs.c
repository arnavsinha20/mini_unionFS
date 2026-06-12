/*
 * mini_unionfs.c
 * A simplified Union Filesystem using FUSE.
 * Implements: layer stacking, Copy-on-Write, whiteout deletion.
 *
 * Usage: ./mini_unionfs <lower_dir> <upper_dir> <mount_dir>
 *
 * Compatible with FUSE 2.x (Ubuntu 22.04 LTS ships libfuse 2.9.x)
 */

#define FUSE_USE_VERSION 26

#include <fuse.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <dirent.h>
#include <limits.h>

/* Use a slightly smaller working size to give room for ".wh." prefix overhead */
#define WH_PREFIX     ".wh."
#define WH_PREFIX_LEN 4
#define SAFE_PATH     (PATH_MAX - WH_PREFIX_LEN - 2)

/* ============================================================
 * GLOBAL STATE
 * ============================================================ */
struct unionfs_state {
    char lower_dir[PATH_MAX];
    char upper_dir[PATH_MAX];
};
#define STATE ((struct unionfs_state *) fuse_get_context()->private_data)

/* ============================================================
 * HELPER: build_path
 * ============================================================ */
static void build_path(char *result, const char *base, const char *rel) {
    snprintf(result, PATH_MAX, "%s%s", base, rel);
}

/* ============================================================
 * HELPER: whiteout_path
 * Constructs the whiteout marker path for a given file path.
 * e.g. /dir/file.txt  ->  upper_dir/dir/.wh.file.txt
 * ============================================================ */
static void whiteout_path(char *result, const char *base, const char *path) {
    char dir_part[PATH_MAX];
    char file_part[PATH_MAX];

    strncpy(dir_part,  path, PATH_MAX - 1); dir_part[PATH_MAX - 1]  = '\0';
    strncpy(file_part, path, PATH_MAX - 1); file_part[PATH_MAX - 1] = '\0';

    char *last_slash = strrchr(dir_part, '/');
    if (last_slash != NULL) {
        /* file_part becomes just the filename after the last slash */
        strncpy(file_part, last_slash + 1, PATH_MAX - 1);
        file_part[PATH_MAX - 1] = '\0';
        *last_slash = '\0'; /* dir_part is now just the directory */
        snprintf(result, PATH_MAX, "%s%s/" WH_PREFIX "%s", base, dir_part, file_part);
    } else {
        snprintf(result, PATH_MAX, "%s/" WH_PREFIX "%s", base, path);
    }
}

/* ============================================================
 * HELPER: resolve_path
 * ============================================================ */
static int resolve_path(const char *path, char *resolved) {
    struct stat st;
    char upper_path[PATH_MAX], lower_path[PATH_MAX], wh_path[PATH_MAX];

    build_path(upper_path, STATE->upper_dir, path);
    build_path(lower_path, STATE->lower_dir, path);
    whiteout_path(wh_path, STATE->upper_dir, path);

    if (lstat(wh_path, &st) == 0)      return -ENOENT;
    if (lstat(upper_path, &st) == 0) { strncpy(resolved, upper_path, PATH_MAX); resolved[PATH_MAX-1]='\0'; return 0; }
    if (lstat(lower_path, &st) == 0) { strncpy(resolved, lower_path, PATH_MAX); resolved[PATH_MAX-1]='\0'; return 0; }
    return -ENOENT;
}

/* ============================================================
 * HELPER: ensure_upper_dir_exists
 * ============================================================ */
static void ensure_upper_dir_exists(const char *path) {
    char upper_path[PATH_MAX], tmp[PATH_MAX];
    strncpy(tmp, path, PATH_MAX); tmp[PATH_MAX-1] = '\0';
    char *slash = strrchr(tmp, '/');
    if (slash && slash != tmp) {
        *slash = '\0';
        build_path(upper_path, STATE->upper_dir, tmp);
        char cmd[PATH_MAX * 2 + 16];
        snprintf(cmd, sizeof(cmd), "mkdir -p '%s'", upper_path);
        system(cmd);
    }
}

/* ============================================================
 * HELPER: copy_to_upper  (Copy-on-Write)
 * ============================================================ */
static int copy_to_upper(const char *path) {
    char lower_path[PATH_MAX], upper_path[PATH_MAX];
    build_path(lower_path, STATE->lower_dir, path);
    build_path(upper_path, STATE->upper_dir, path);
    ensure_upper_dir_exists(path);
    char cmd[PATH_MAX * 3 + 16];
    snprintf(cmd, sizeof(cmd), "cp -p '%s' '%s'", lower_path, upper_path);
    return (system(cmd) != 0) ? -EIO : 0;
}

/* ============================================================
 * FUSE CALLBACK: unionfs_getattr
 * FUSE 2.x: no fuse_file_info* parameter
 * ============================================================ */
static int unionfs_getattr(const char *path, struct stat *stbuf) {
    char resolved[PATH_MAX];
    int ret = resolve_path(path, resolved);
    if (ret != 0) return ret;
    if (lstat(resolved, stbuf) == -1) return -errno;
    return 0;
}

/* ============================================================
 * FUSE CALLBACK: unionfs_readdir
 * FUSE 2.x: no fuse_readdir_flags, filler takes 4 args
 * ============================================================ */
static int unionfs_readdir(const char *path, void *buf, fuse_fill_dir_t filler,
                           off_t offset, struct fuse_file_info *fi) {
    (void) offset; (void) fi;

    char upper_path[PATH_MAX], lower_path[PATH_MAX];
    build_path(upper_path, STATE->upper_dir, path);
    build_path(lower_path, STATE->lower_dir, path);

    char seen[4096][NAME_MAX + 1];
    int seen_count = 0;

    filler(buf, ".", NULL, 0);
    filler(buf, "..", NULL, 0);

    /* Pass 1: upper_dir */
    DIR *upper_dp = opendir(upper_path);
    if (upper_dp) {
        struct dirent *de;
        while ((de = readdir(upper_dp)) != NULL) {
            if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
            if (strncmp(de->d_name, WH_PREFIX, WH_PREFIX_LEN) == 0) continue;
            if (seen_count < 4096) strncpy(seen[seen_count++], de->d_name, NAME_MAX);
            filler(buf, de->d_name, NULL, 0);
        }
        closedir(upper_dp);
    }

    /* Pass 2: lower_dir */
    DIR *lower_dp = opendir(lower_path);
    if (lower_dp) {
        struct dirent *de;
        while ((de = readdir(lower_dp)) != NULL) {
            if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;

            /* Check whiteout: build path manually to avoid truncation warning */
            char wh_name[NAME_MAX + WH_PREFIX_LEN + 1];
            snprintf(wh_name, sizeof(wh_name), WH_PREFIX "%s", de->d_name);
            char wh_check[PATH_MAX];
            snprintf(wh_check, PATH_MAX, "%s/%s", upper_path, wh_name);
            struct stat wh_st;
            if (lstat(wh_check, &wh_st) == 0) continue;

            int already_seen = 0;
            for (int i = 0; i < seen_count; i++)
                if (!strcmp(seen[i], de->d_name)) { already_seen = 1; break; }

            if (!already_seen) {
                if (seen_count < 4096) strncpy(seen[seen_count++], de->d_name, NAME_MAX);
                filler(buf, de->d_name, NULL, 0);
            }
        }
        closedir(lower_dp);
    }

    return 0;
}

/* ============================================================
 * FUSE CALLBACK: unionfs_open
 * ============================================================ */
static int unionfs_open(const char *path, struct fuse_file_info *fi) {
    char upper_path[PATH_MAX], lower_path[PATH_MAX];
    struct stat st;
    build_path(upper_path, STATE->upper_dir, path);
    build_path(lower_path, STATE->lower_dir, path);

    int is_write = (fi->flags & O_WRONLY) || (fi->flags & O_RDWR) ||
                   (fi->flags & O_APPEND) || (fi->flags & O_TRUNC);

    if (is_write && lstat(upper_path, &st) != 0 && lstat(lower_path, &st) == 0) {
        int ret = copy_to_upper(path);
        if (ret != 0) return ret;
    }

    char resolved[PATH_MAX];
    return resolve_path(path, resolved);
}

/* ============================================================
 * FUSE CALLBACK: unionfs_read
 * ============================================================ */
static int unionfs_read(const char *path, char *buf, size_t size,
                        off_t offset, struct fuse_file_info *fi) {
    (void) fi;
    char resolved[PATH_MAX];
    int ret = resolve_path(path, resolved);
    if (ret != 0) return ret;

    int fd = open(resolved, O_RDONLY);
    if (fd == -1) return -errno;

    int bytes = pread(fd, buf, size, offset);
    if (bytes == -1) bytes = -errno;
    close(fd);
    return bytes;
}

/* ============================================================
 * FUSE CALLBACK: unionfs_write
 * ============================================================ */
static int unionfs_write(const char *path, const char *buf, size_t size,
                         off_t offset, struct fuse_file_info *fi) {
    (void) fi;
    char upper_path[PATH_MAX];
    build_path(upper_path, STATE->upper_dir, path);

    int fd = open(upper_path, O_WRONLY | O_CREAT, 0644);
    if (fd == -1) return -errno;

    int bytes = pwrite(fd, buf, size, offset);
    if (bytes == -1) bytes = -errno;
    close(fd);
    return bytes;
}

/* ============================================================
 * FUSE CALLBACK: unionfs_create
 * ============================================================ */
static int unionfs_create(const char *path, mode_t mode, struct fuse_file_info *fi) {
    (void) fi;
    char upper_path[PATH_MAX];
    build_path(upper_path, STATE->upper_dir, path);
    ensure_upper_dir_exists(path);

    int fd = open(upper_path, O_CREAT | O_WRONLY | O_TRUNC, mode);
    if (fd == -1) return -errno;
    close(fd);
    return 0;
}

/* ============================================================
 * FUSE CALLBACK: unionfs_unlink
 * ============================================================ */
static int unionfs_unlink(const char *path) {
    char upper_path[PATH_MAX], lower_path[PATH_MAX], wh_path[PATH_MAX];
    struct stat st;
    build_path(upper_path, STATE->upper_dir, path);
    build_path(lower_path, STATE->lower_dir, path);
    whiteout_path(wh_path, STATE->upper_dir, path);

    if (lstat(upper_path, &st) == 0) {
        if (unlink(upper_path) == -1) return -errno;
        if (lstat(lower_path, &st) == 0) {
            int fd = open(wh_path, O_CREAT | O_WRONLY, 0644);
            if (fd != -1) close(fd);
        }
        return 0;
    }

    if (lstat(lower_path, &st) == 0) {
        ensure_upper_dir_exists(path);
        int fd = open(wh_path, O_CREAT | O_WRONLY, 0644);
        if (fd == -1) return -errno;
        close(fd);
        return 0;
    }

    return -ENOENT;
}

/* ============================================================
 * FUSE CALLBACK: unionfs_mkdir
 * ============================================================ */
static int unionfs_mkdir(const char *path, mode_t mode) {
    char upper_path[PATH_MAX];
    build_path(upper_path, STATE->upper_dir, path);
    if (mkdir(upper_path, mode) == -1) return -errno;
    return 0;
}

/* ============================================================
 * FUSE CALLBACK: unionfs_rmdir
 * ============================================================ */
static int unionfs_rmdir(const char *path) {
    char upper_path[PATH_MAX];
    build_path(upper_path, STATE->upper_dir, path);
    struct stat st;
    if (lstat(upper_path, &st) == 0) {
        if (rmdir(upper_path) == -1) return -errno;
        return 0;
    }
    return -ENOENT;
}

/* ============================================================
 * FUSE CALLBACK: unionfs_truncate
 * FUSE 2.x: no fuse_file_info* parameter
 * ============================================================ */
static int unionfs_truncate(const char *path, off_t size) {
    char upper_path[PATH_MAX], lower_path[PATH_MAX];
    struct stat st;
    build_path(upper_path, STATE->upper_dir, path);
    build_path(lower_path, STATE->lower_dir, path);

    if (lstat(upper_path, &st) != 0 && lstat(lower_path, &st) == 0) {
        int ret = copy_to_upper(path);
        if (ret != 0) return ret;
    }

    if (truncate(upper_path, size) == -1) return -errno;
    return 0;
}

/* ============================================================
 * FUSE OPERATIONS TABLE
 * ============================================================ */
static struct fuse_operations unionfs_oper = {
    .getattr  = unionfs_getattr,
    .readdir  = unionfs_readdir,
    .open     = unionfs_open,
    .read     = unionfs_read,
    .write    = unionfs_write,
    .create   = unionfs_create,
    .unlink   = unionfs_unlink,
    .mkdir    = unionfs_mkdir,
    .rmdir    = unionfs_rmdir,
    .truncate = unionfs_truncate,
};

/* ============================================================
 * MAIN
 * ============================================================ */
int main(int argc, char *argv[]) {
    if (argc < 4) {
        fprintf(stderr, "Usage: %s <lower_dir> <upper_dir> <mount_dir>\n", argv[0]);
        return 1;
    }

    struct unionfs_state *state = malloc(sizeof(struct unionfs_state));
    if (!state) { perror("malloc"); return 1; }

    if (!realpath(argv[1], state->lower_dir)) { perror("realpath lower_dir"); free(state); return 1; }
    if (!realpath(argv[2], state->upper_dir)) { perror("realpath upper_dir"); free(state); return 1; }

    printf("Mini-UnionFS starting...\n");
    printf("  lower_dir : %s\n", state->lower_dir);
    printf("  upper_dir : %s\n", state->upper_dir);
    printf("  mount_dir : %s\n", argv[3]);

    char *fuse_argv[5];
    fuse_argv[0] = argv[0];
    fuse_argv[1] = argv[3];
    fuse_argv[2] = "-f";
    fuse_argv[3] = "-s";
    fuse_argv[4] = NULL;

    return fuse_main(4, fuse_argv, &unionfs_oper, state);
}
