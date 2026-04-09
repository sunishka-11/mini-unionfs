#define FUSE_USE_VERSION 31

#include <fuse.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <dirent.h>
#include <unistd.h>
#include <sys/stat.h>
#include <libgen.h>

// Global state passed to fuse_main
struct mini_unionfs_state {
    char *lower_dir;
    char *upper_dir;
};

#define UNIONFS_DATA ((struct mini_unionfs_state *) fuse_get_context()->private_data)

// --- Helper Functions ---

// Constructs a full path given a base directory and a relative FUSE path
static void build_path(char *dest, const char *base, const char *path) {
    snprintf(dest, PATH_MAX, "%s%s", base, path);
}

// Constructs the whiteout file path (e.g., /upper/.wh.config.txt)
static void build_whiteout_path(char *dest, const char *upper_dir, const char *path) {
    char path_copy1[PATH_MAX];
    char path_copy2[PATH_MAX];
    
    // Safely copy the path to local buffers to avoid modifying the original const string
    strncpy(path_copy1, path, PATH_MAX - 1);
    path_copy1[PATH_MAX - 1] = '\0';
    strncpy(path_copy2, path, PATH_MAX - 1);
    path_copy2[PATH_MAX - 1] = '\0';
    
    char *dir = dirname(path_copy1);
    char *base = basename(path_copy2);
    
    if (strcmp(dir, "/") == 0 || strcmp(dir, ".") == 0) {
        snprintf(dest, PATH_MAX, "%s/.wh.%s", upper_dir, base);
    } else {
        snprintf(dest, PATH_MAX, "%s%s/.wh.%s", upper_dir, dir, base);
    }
}

// Resolves path based on Whiteout, Upper, and Lower rules
static int resolve_path(const char *path, char *resolved_path) {
    struct mini_unionfs_state *state = UNIONFS_DATA;
    char upper_path[PATH_MAX];
    char lower_path[PATH_MAX];
    char whiteout_path[PATH_MAX];

    build_whiteout_path(whiteout_path, state->upper_dir, path);
    build_path(upper_path, state->upper_dir, path);
    build_path(lower_path, state->lower_dir, path);

    // 1. Check if whiteouted
    if (access(whiteout_path, F_OK) == 0) {
        return -ENOENT;
    }

    // 2. Check upper dir
    if (access(upper_path, F_OK) == 0) {
        strcpy(resolved_path, upper_path);
        return 0;
    }

    // 3. Check lower dir
    if (access(lower_path, F_OK) == 0) {
        strcpy(resolved_path, lower_path);
        return 0;
    }

    // 4. Otherwise, not found
    return -ENOENT;
}

// Triggers Copy-on-Write: copies a file from lower to upper
static int copy_on_write(const char *path) {
    struct mini_unionfs_state *state = UNIONFS_DATA;
    char lower_path[PATH_MAX];
    char upper_path[PATH_MAX];
    
    build_path(lower_path, state->lower_dir, path);
    build_path(upper_path, state->upper_dir, path);

    int fd_in = open(lower_path, O_RDONLY);
    if (fd_in == -1) return -errno;

    struct stat st;
    fstat(fd_in, &st);

    int fd_out = open(upper_path, O_WRONLY | O_CREAT | O_TRUNC, st.st_mode);
    if (fd_out == -1) {
        close(fd_in);
        return -errno;
    }

    char buf[4096];
    ssize_t bytes;
    while ((bytes = read(fd_in, buf, sizeof(buf))) > 0) {
        write(fd_out, buf, bytes);
    }

    close(fd_in);
    close(fd_out);
    return 0;
}

// --- FUSE Operations ---

static int unionfs_getattr(const char *path, struct stat *stbuf, struct fuse_file_info *fi) {
    char resolved_path[PATH_MAX];
    int res = resolve_path(path, resolved_path);
    
    if (res != 0) return res;

    if (lstat(resolved_path, stbuf) == -1)
        return -errno;

    return 0;
}

static int unionfs_readdir(const char *path, void *buf, fuse_fill_dir_t filler,
                           off_t offset, struct fuse_file_info *fi,
                           enum fuse_readdir_flags flags) {
    struct mini_unionfs_state *state = UNIONFS_DATA;
    char upper_path[PATH_MAX];
    char lower_path[PATH_MAX];
    
    build_path(upper_path, state->upper_dir, path);
    build_path(lower_path, state->lower_dir, path);

    filler(buf, ".", NULL, 0, 0);
    filler(buf, "..", NULL, 0, 0);

    DIR *dp;
    struct dirent *de;

    // Read lower directory
    dp = opendir(lower_path);
    if (dp != NULL) {
        while ((de = readdir(dp)) != NULL) {
            if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
            
            // Check if whiteouted in upper
            char whiteout_check[PATH_MAX];
            snprintf(whiteout_check, PATH_MAX, "%s/.wh.%s", upper_path, de->d_name);
            if (access(whiteout_check, F_OK) == 0) continue;

            filler(buf, de->d_name, NULL, 0, 0);
        }
        closedir(dp);
    }

    // Read upper directory
    dp = opendir(upper_path);
    if (dp != NULL) {
        while ((de = readdir(dp)) != NULL) {
            if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
            
            // Skip showing the actual whiteout files to the user
            if (strncmp(de->d_name, ".wh.", 4) == 0) continue;

            filler(buf, de->d_name, NULL, 0, 0);
        }
        closedir(dp);
    }

    return 0;
}

static int unionfs_open(const char *path, struct fuse_file_info *fi) {
    char resolved_path[PATH_MAX];
    int res = resolve_path(path, resolved_path);
    if (res != 0) return res;

    struct mini_unionfs_state *state = UNIONFS_DATA;
    char lower_path[PATH_MAX];
    build_path(lower_path, state->lower_dir, path);

    // If writing and file is ONLY in lower dir -> Trigger CoW
    if ((fi->flags & O_ACCMODE) != O_RDONLY) {
        if (strcmp(resolved_path, lower_path) == 0) {
            int cow_res = copy_on_write(path);
            if (cow_res != 0) return cow_res;
            build_path(resolved_path, state->upper_dir, path);
        }
    }

    int fd = open(resolved_path, fi->flags);
    if (fd == -1) return -errno;

    fi->fh = fd;
    return 0;
}

static int unionfs_read(const char *path, char *buf, size_t size, off_t offset, struct fuse_file_info *fi) {
    int res = pread(fi->fh, buf, size, offset);
    if (res == -1) res = -errno;
    return res;
}

static int unionfs_write(const char *path, const char *buf, size_t size, off_t offset, struct fuse_file_info *fi) {
    int res = pwrite(fi->fh, buf, size, offset);
    if (res == -1) res = -errno;
    return res;
}

static int unionfs_create(const char *path, mode_t mode, struct fuse_file_info *fi) {
    struct mini_unionfs_state *state = UNIONFS_DATA;
    char upper_path[PATH_MAX];
    build_path(upper_path, state->upper_dir, path);

    int fd = open(upper_path, fi->flags, mode);
    if (fd == -1) return -errno;

    fi->fh = fd;
    return 0;
}

static int unionfs_unlink(const char *path) {
    char resolved_path[PATH_MAX];
    int res = resolve_path(path, resolved_path);
    if (res != 0) return res;

    struct mini_unionfs_state *state = UNIONFS_DATA;
    char upper_path[PATH_MAX];
    char lower_path[PATH_MAX];
    
    build_path(upper_path, state->upper_dir, path);
    build_path(lower_path, state->lower_dir, path);

    if (strcmp(resolved_path, upper_path) == 0) {
        // If in upper_dir -> physical unlink
        res = unlink(upper_path);
        if (res == -1) return -errno;
        
        // If it also exists in lower, we must now mask it with a whiteout
        if (access(lower_path, F_OK) == 0) {
            char whiteout_path[PATH_MAX];
            build_whiteout_path(whiteout_path, state->upper_dir, path);
            open(whiteout_path, O_CREAT | O_WRONLY, 0644); 
        }
    } else if (strcmp(resolved_path, lower_path) == 0) {
        // If in lower_dir -> create upper_dir/.wh.<filename>
        char whiteout_path[PATH_MAX];
        build_whiteout_path(whiteout_path, state->upper_dir, path);
        int fd = open(whiteout_path, O_CREAT | O_WRONLY, 0644);
        if (fd == -1) return -errno;
        close(fd);
    }

    return 0;
}

static int unionfs_mkdir(const char *path, mode_t mode) {
    struct mini_unionfs_state *state = UNIONFS_DATA;
    char upper_path[PATH_MAX];
    build_path(upper_path, state->upper_dir, path);

    int res = mkdir(upper_path, mode);
    if (res == -1) return -errno;
    return 0;
}

static int unionfs_rmdir(const char *path) {
    struct mini_unionfs_state *state = UNIONFS_DATA;
    char upper_path[PATH_MAX];
    build_path(upper_path, state->upper_dir, path);

    int res = rmdir(upper_path);
    if (res == -1) return -errno;
    return 0;
}

static struct fuse_operations unionfs_oper = {
    .getattr    = unionfs_getattr,
    .readdir    = unionfs_readdir,
    .open       = unionfs_open,
    .read       = unionfs_read,
    .write      = unionfs_write,
    .create     = unionfs_create,
    .unlink     = unionfs_unlink,
    .mkdir      = unionfs_mkdir,
    .rmdir      = unionfs_rmdir,
};

int main(int argc, char *argv[]) {
    if (argc < 4) {
        fprintf(stderr, "Usage: %s <lower_dir> <upper_dir> <mount_point> [fuse_options]\n", argv[0]);
        return 1;
    }

    struct mini_unionfs_state *unionfs_data = malloc(sizeof(struct mini_unionfs_state));
    unionfs_data->lower_dir = realpath(argv[1], NULL);
    unionfs_data->upper_dir = realpath(argv[2], NULL);

    if (!unionfs_data->lower_dir || !unionfs_data->upper_dir) {
        fprintf(stderr, "Error resolving absolute paths for upper/lower directories.\n");
        return 1;
    }

    argv[1] = argv[3]; 
    for (int i = 2; i < argc - 2; i++) {
        argv[i] = argv[i + 2]; 
    }
    argc -= 2;

    int fuse_stat = fuse_main(argc, argv, &unionfs_oper, unionfs_data);

    free(unionfs_data->lower_dir);
    free(unionfs_data->upper_dir);
    free(unionfs_data);

    return fuse_stat;
}
