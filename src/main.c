#define FUSE_USE_VERSION 317

#include <fuse3/fuse.h>

#include <assert.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

struct wd_fs {
    char *backing_root;
    char *materializer;
    char *incoming_index;
    char *revision_pin;
    char *user_agent;
    unsigned int page_size;
    pthread_mutex_t materialize_mu;
};

static void *xmalloc(size_t size) {
    void *ptr = malloc(size);
    if (ptr == NULL) {
        perror("malloc");
        exit(1);
    }
    return ptr;
}

static char *xstrdup(const char *value) {
    if (value == NULL) {
        return NULL;
    }

    char *copy = strdup(value);
    if (copy == NULL) {
        perror("strdup");
        exit(1);
    }
    return copy;
}

static void free_and_replace(char **slot, const char *value) {
    free(*slot);
    *slot = xstrdup(value);
}

static int mkdir_p(const char *path, mode_t mode) {
    char buffer[PATH_MAX];
    size_t length;

    if (path == NULL || path[0] == '\0') {
        return -EINVAL;
    }

    length = strlen(path);
    if (length >= sizeof(buffer)) {
        return -ENAMETOOLONG;
    }

    memcpy(buffer, path, length + 1);

    for (char *cursor = buffer + 1; *cursor != '\0'; cursor++) {
        if (*cursor != '/') {
            continue;
        }

        *cursor = '\0';
        if (mkdir(buffer, mode) != 0 && errno != EEXIST) {
            return -errno;
        }
        *cursor = '/';
    }

    if (mkdir(buffer, mode) != 0 && errno != EEXIST) {
        return -errno;
    }

    return 0;
}

static bool path_exists(const char *path) {
    struct stat st;
    return lstat(path, &st) == 0;
}

static char *join_paths(const char *left, const char *right) {
    size_t left_len = strlen(left);
    size_t right_len = strlen(right);
    bool need_slash = left_len > 0 && left[left_len - 1] != '/';
    bool trim_right = right_len > 0 && right[0] == '/';
    size_t total = left_len + (need_slash ? 1 : 0) + right_len - (trim_right ? 1 : 0) + 1;
    char *result = xmalloc(total);

    snprintf(result, total, "%s%s%s", left, need_slash ? "/" : "", trim_right ? right + 1 : right);
    return result;
}

static int write_text_file(const char *path, const char *contents, mode_t mode) {
    FILE *stream = fopen(path, "w");
    if (stream == NULL) {
        return -errno;
    }

    if (fputs(contents, stream) == EOF) {
        int err = errno;
        fclose(stream);
        return -err;
    }

    if (fclose(stream) != 0) {
        return -errno;
    }

    if (chmod(path, mode) != 0) {
        return -errno;
    }

    return 0;
}

static void json_write_string(FILE *stream, const char *value) {
    fputc('"', stream);
    for (const unsigned char *cursor = (const unsigned char *)value; *cursor != '\0'; cursor++) {
        switch (*cursor) {
        case '\\':
        case '"':
            fputc('\\', stream);
            fputc(*cursor, stream);
            break;
        case '\n':
            fputs("\\n", stream);
            break;
        case '\r':
            fputs("\\r", stream);
            break;
        case '\t':
            fputs("\\t", stream);
            break;
        default:
            if (*cursor < 0x20) {
                fprintf(stream, "\\u%04x", *cursor);
            } else {
                fputc(*cursor, stream);
            }
            break;
        }
    }
    fputc('"', stream);
}

static int write_snapshot_file(struct wd_fs *fs) {
    char created_at[32];
    time_t now = time(NULL);
    struct tm utc_tm;
    char *path = join_paths(fs->backing_root, "snapshot.json");
    FILE *stream;

    if (gmtime_r(&now, &utc_tm) == NULL) {
        free(path);
        return -errno;
    }

    if (strftime(created_at, sizeof(created_at), "%Y-%m-%dT%H:%M:%SZ", &utc_tm) == 0) {
        free(path);
        return -EINVAL;
    }

    stream = fopen(path, "w");
    if (stream == NULL) {
        free(path);
        return -errno;
    }

    fputs("{\n  \"kind\": \"wd-fuse-snapshot\",\n  \"cache_root\": ", stream);
    json_write_string(stream, fs->backing_root);
    fputs(",\n  \"created_at\": ", stream);
    json_write_string(stream, created_at);
    fputs(",\n  \"page_size\": ", stream);
    fprintf(stream, "%u", fs->page_size);
    fputs(",\n  \"revision_pin\": ", stream);
    if (fs->revision_pin != NULL) {
        json_write_string(stream, fs->revision_pin);
    } else {
        fputs("null", stream);
    }
    fputs(",\n  \"incoming_index\": ", stream);
    if (fs->incoming_index != NULL) {
        json_write_string(stream, fs->incoming_index);
    } else {
        fputs("null", stream);
    }
    fputs("\n}\n", stream);

    if (fclose(stream) != 0) {
        int err = errno;
        free(path);
        return -err;
    }

    if (chmod(path, 0644) != 0) {
        int err = errno;
        free(path);
        return -err;
    }

    free(path);
    return 0;
}

static int ensure_root_scaffold(struct wd_fs *fs) {
    int err = mkdir_p(fs->backing_root, 0755);
    if (err != 0) {
        return err;
    }

    char *entities_path = join_paths(fs->backing_root, "entities");
    err = mkdir_p(entities_path, 0755);
    free(entities_path);
    if (err != 0) {
        return err;
    }

    char *readme_path = join_paths(fs->backing_root, "README.txt");
    const char *readme =
        "wd-fuse v0 backing tree\n"
        "\n"
        "Root layout:\n"
        "  /entities/<id>/truthy         best-rank graph projection\n"
        "  /entities/<id>/full           statement directories with rank/qualifier/reference detail\n"
        "  /entities/<id>/incoming       locally indexed reverse edges\n"
        "  /entities/<id>/raw.json       raw Special:EntityData JSON\n"
        "  /entities/<id>/raw.ttl        raw Special:EntityData Turtle (dump flavor)\n"
        "\n"
        "This cache is mount-private by default. Entities are materialized on first access and then frozen for the life of the mount generation.\n";
    err = write_text_file(readme_path, readme, 0644);
    free(readme_path);
    if (err != 0) {
        return err;
    }

    return write_snapshot_file(fs);
}

static bool is_supported_entity_id(const char *entity_id) {
    size_t length;

    if (entity_id == NULL) {
        return false;
    }

    length = strlen(entity_id);
    if (length < 2) {
        return false;
    }

    if (entity_id[0] != 'Q' && entity_id[0] != 'P') {
        return false;
    }

    if (!isdigit((unsigned char)entity_id[1]) || entity_id[1] == '0') {
        return false;
    }

    for (size_t i = 2; i < length; i++) {
        if (!isdigit((unsigned char)entity_id[i])) {
            return false;
        }
    }

    return true;
}

static bool extract_entity_id(const char *path, char *entity_id, size_t entity_id_size) {
    const char *prefix = "/entities/";
    const char *start;
    const char *end;
    size_t length;

    if (strncmp(path, prefix, strlen(prefix)) != 0) {
        return false;
    }

    start = path + strlen(prefix);
    if (*start == '\0') {
        return false;
    }

    end = strchr(start, '/');
    length = end == NULL ? strlen(start) : (size_t)(end - start);
    if (length == 0 || length >= entity_id_size) {
        return false;
    }

    memcpy(entity_id, start, length);
    entity_id[length] = '\0';
    return is_supported_entity_id(entity_id);
}

#define MATERIALIZER_ARGV_MAX 20

static int run_materializer(struct wd_fs *fs, const char *entity_id) {
    char page_size[32];
    const char *argv[MATERIALIZER_ARGV_MAX];
    int argc = 0;
    pid_t child;
    int status = 0;

    snprintf(page_size, sizeof(page_size), "%u", fs->page_size);

    argv[argc++] = "python3";
    argv[argc++] = fs->materializer;
    argv[argc++] = "--backing-root";
    argv[argc++] = fs->backing_root;
    argv[argc++] = "--entity-id";
    argv[argc++] = entity_id;
    argv[argc++] = "--page-size";
    argv[argc++] = page_size;
    argv[argc++] = "--user-agent";
    argv[argc++] = fs->user_agent;
    if (fs->incoming_index != NULL) {
        argv[argc++] = "--incoming-index";
        argv[argc++] = fs->incoming_index;
    }
    if (fs->revision_pin != NULL) {
        argv[argc++] = "--revision-pin";
        argv[argc++] = fs->revision_pin;
    }
    assert(argc < MATERIALIZER_ARGV_MAX);
    argv[argc] = NULL;

    child = fork();
    if (child < 0) {
        return -errno;
    }

    if (child == 0) {
        execvp(argv[0], (char *const *)argv);
        perror("execvp");
        _exit(127);
    }

    if (waitpid(child, &status, 0) < 0) {
        return -errno;
    }

    if (WIFEXITED(status)) {
        switch (WEXITSTATUS(status)) {
        case 0:
            return 0;
        case 2:
            return -ENOENT;
        default:
            return -EIO;
        }
    }

    return -EIO;
}

static char *entity_root_path(struct wd_fs *fs, const char *entity_id) {
    char *entities_dir = join_paths(fs->backing_root, "entities");
    char *root = join_paths(entities_dir, entity_id);
    free(entities_dir);
    return root;
}

static int ensure_entity_materialized(struct wd_fs *fs, const char *path) {
    char entity_id[64];
    char *root;
    int err = 0;

    if (!extract_entity_id(path, entity_id, sizeof(entity_id))) {
        return 0;
    }

    /* Fast path: check entity root directory, not the full FUSE path.
     * Checking the full path would miss cases where the entity is already
     * materialized but a particular sub-path (e.g. a property the entity
     * lacks) simply doesn't exist, causing a spurious materializer fork. */
    root = entity_root_path(fs, entity_id);
    if (path_exists(root)) {
        free(root);
        return 0;
    }
    free(root);

    if (pthread_mutex_lock(&fs->materialize_mu) != 0) {
        return -EIO;
    }

    root = entity_root_path(fs, entity_id);
    if (!path_exists(root)) {
        err = run_materializer(fs, entity_id);
    }

    free(root);
    pthread_mutex_unlock(&fs->materialize_mu);
    return err;
}

static char *backing_path(struct wd_fs *fs, const char *path) {
    return join_paths(fs->backing_root, path);
}

static struct wd_fs *fs_from_context(void) {
    struct fuse_context *ctx = fuse_get_context();
    return (struct wd_fs *)ctx->private_data;
}

static int mirror_getattr(const char *path, struct stat *stbuf, struct fuse_file_info *fi) {
    struct wd_fs *fs = fs_from_context();
    char *real_path;
    int err;

    (void)fi;

    err = ensure_entity_materialized(fs, path);
    if (err != 0) {
        return err;
    }

    real_path = backing_path(fs, path);
    if (lstat(real_path, stbuf) != 0) {
        err = -errno;
        free(real_path);
        return err;
    }

    free(real_path);
    return 0;
}

static int mirror_readlink(const char *path, char *buf, size_t size) {
    struct wd_fs *fs = fs_from_context();
    char *real_path;
    ssize_t count;
    int err;

    err = ensure_entity_materialized(fs, path);
    if (err != 0) {
        return err;
    }

    real_path = backing_path(fs, path);
    count = readlink(real_path, buf, size - 1);
    if (count < 0) {
        err = -errno;
        free(real_path);
        return err;
    }

    buf[count] = '\0';
    free(real_path);
    return 0;
}

static int mirror_access(const char *path, int mask) {
    struct wd_fs *fs = fs_from_context();
    char *real_path;
    int err;

    if ((mask & W_OK) != 0) {
        return -EROFS;
    }

    err = ensure_entity_materialized(fs, path);
    if (err != 0) {
        return err;
    }

    real_path = backing_path(fs, path);
    if (access(real_path, mask) != 0) {
        err = -errno;
        free(real_path);
        return err;
    }

    free(real_path);
    return 0;
}

static int mirror_readdir(const char *path, void *buf, fuse_fill_dir_t filler, off_t offset,
                          struct fuse_file_info *fi, enum fuse_readdir_flags flags) {
    struct wd_fs *fs = fs_from_context();
    char *real_path;
    DIR *directory;
    struct dirent *entry;
    int err;

    (void)offset;
    (void)fi;
    (void)flags;

    err = ensure_entity_materialized(fs, path);
    if (err != 0) {
        return err;
    }

    real_path = backing_path(fs, path);
    directory = opendir(real_path);
    if (directory == NULL) {
        err = -errno;
        free(real_path);
        return err;
    }

    filler(buf, ".", NULL, 0, FUSE_FILL_DIR_DEFAULTS);
    filler(buf, "..", NULL, 0, FUSE_FILL_DIR_DEFAULTS);

    while ((entry = readdir(directory)) != NULL) {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) {
            continue;
        }

        if (filler(buf, entry->d_name, NULL, 0, FUSE_FILL_DIR_DEFAULTS) != 0) {
            break;
        }
    }

    closedir(directory);
    free(real_path);
    return 0;
}

static int mirror_open(const char *path, struct fuse_file_info *fi) {
    struct wd_fs *fs = fs_from_context();
    char *real_path;
    int fd;
    int err;

    if ((fi->flags & O_ACCMODE) != O_RDONLY) {
        return -EROFS;
    }

    err = ensure_entity_materialized(fs, path);
    if (err != 0) {
        return err;
    }

    real_path = backing_path(fs, path);
    fd = open(real_path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        err = -errno;
        free(real_path);
        return err;
    }

    fi->fh = (uint64_t)fd;
    fi->keep_cache = 1;

    free(real_path);
    return 0;
}

static int mirror_read(const char *path, char *buf, size_t size, off_t offset, struct fuse_file_info *fi) {
    ssize_t count;

    (void)path;

    count = pread((int)fi->fh, buf, size, offset);
    if (count < 0) {
        return -errno;
    }

    return (int)count;
}

static int mirror_release(const char *path, struct fuse_file_info *fi) {
    (void)path;

    if (close((int)fi->fh) != 0) {
        return -errno;
    }

    return 0;
}

static int mirror_statfs(const char *path, struct statvfs *stbuf) {
    struct wd_fs *fs = fs_from_context();

    (void)path;

    /* statvfs reports available space on the backing root; no entity
     * materialization is needed or appropriate here. */
    if (statvfs(fs->backing_root, stbuf) != 0) {
        return -errno;
    }

    return 0;
}

static void *mirror_init(struct fuse_conn_info *conn, struct fuse_config *cfg) {
    (void)conn;

    cfg->kernel_cache = 1;
    cfg->entry_timeout = 60.0;
    cfg->attr_timeout = 60.0;
    cfg->negative_timeout = 5.0;
    cfg->use_ino = 1;

    return fuse_get_context()->private_data;
}

static void mirror_destroy(void *private_data) {
    (void)private_data;
}

static char *default_cache_root(void) {
    const char *base = getenv("XDG_CACHE_HOME");
    char fallback[PATH_MAX];
    char timestamp[32];
    time_t now = time(NULL);
    struct tm utc_tm;

    if (base == NULL || base[0] == '\0') {
        const char *home = getenv("HOME");
        if (home == NULL || home[0] == '\0') {
            home = ".";
        }
        snprintf(fallback, sizeof(fallback), "%s/.cache", home);
        base = fallback;
    }

    if (gmtime_r(&now, &utc_tm) == NULL) {
        perror("gmtime_r");
        exit(1);
    }

    if (strftime(timestamp, sizeof(timestamp), "%Y%m%dT%H%M%SZ", &utc_tm) == 0) {
        fprintf(stderr, "failed to build cache generation timestamp\n");
        exit(1);
    }

    size_t needed = strlen(base) + strlen("/wd-fuse/") + strlen(timestamp) + 32;
    char *path = xmalloc(needed);
    snprintf(path, needed, "%s/wd-fuse/%s-%ld", base, timestamp, (long)getpid());
    return path;
}

static void print_help(const char *program) {
    printf("Usage: %s [wd-fuse options] <mountpoint> [FUSE options]\n"
           "\n"
           "wd-fuse options:\n"
           "  --cache-root PATH        Backing cache root. Defaults to a fresh mount generation under ~/.cache/wd-fuse.\n"
           "  --incoming-index PATH    JSON/JSONL local reverse-edge index, file or shard directory.\n"
           "  --revision-pin REV       Pin Special:EntityData fetches to one revision.\n"
           "  --page-size N            Page large value directories after N entries. Default: 256.\n"
           "  --materializer PATH      Python materializer script. Default: %s\n"
           "  --user-agent VALUE       HTTP User-Agent for Wikidata requests.\n"
           "  --help                   Show this help.\n"
           "\n"
           "Mount behavior:\n"
           "  - read-only libfuse high-level API surface\n"
           "  - on-demand entity materialization under /entities/<id>\n"
           "  - mount-private generation cache for snapshot stability\n"
           "\n"
           "Useful FUSE options:\n"
           "  -f                       Run in foreground (useful for debugging; errors stay visible).\n"
           "  -d                       Enable FUSE debug output (implies -f).\n"
           "  -o allow_other           Allow users other than the mounter to access the mount.\n"
           "  -o auto_unmount          Automatically unmount when the process exits.\n",
           program, WD_FUSE_DEFAULT_MATERIALIZER);
}

static unsigned int parse_page_size(const char *value) {
    char *endptr;
    unsigned long val = strtoul(value, &endptr, 10);
    if (endptr == value || *endptr != '\0' || val == 0 || val > UINT_MAX) {
        fprintf(stderr, "--page-size: invalid value '%s', must be a positive integer\n", value);
        exit(2);
    }
    return (unsigned int)val;
}

static bool read_option_value(int argc, char **argv, int *index, const char **out) {
    if (*index + 1 >= argc) {
        return false;
    }
    *index += 1;
    *out = argv[*index];
    return true;
}

static void parse_args(int argc, char **argv, struct wd_fs *fs, int *fuse_argc_out, char ***fuse_argv_out) {
    char **fuse_argv = xmalloc(sizeof(char *) * (size_t)(argc + 4));
    int fuse_argc = 0;
    char *mount_opts = xstrdup("ro,default_permissions,fsname=wd-fuse,subtype=wikidata");

    fuse_argv[fuse_argc++] = argv[0];

    for (int i = 1; i < argc; i++) {
        const char *value = NULL;
        char *arg = argv[i];

        if (strcmp(arg, "--help") == 0) {
            print_help(argv[0]);
            exit(0);
        } else if (strncmp(arg, "--cache-root=", 13) == 0) {
            free_and_replace(&fs->backing_root, arg + 13);
        } else if (strcmp(arg, "--cache-root") == 0) {
            if (!read_option_value(argc, argv, &i, &value)) {
                fprintf(stderr, "--cache-root requires a value\n");
                exit(2);
            }
            free_and_replace(&fs->backing_root, value);
        } else if (strncmp(arg, "--incoming-index=", 17) == 0) {
            free_and_replace(&fs->incoming_index, arg + 17);
        } else if (strcmp(arg, "--incoming-index") == 0) {
            if (!read_option_value(argc, argv, &i, &value)) {
                fprintf(stderr, "--incoming-index requires a value\n");
                exit(2);
            }
            free_and_replace(&fs->incoming_index, value);
        } else if (strncmp(arg, "--revision-pin=", 15) == 0) {
            free_and_replace(&fs->revision_pin, arg + 15);
        } else if (strcmp(arg, "--revision-pin") == 0) {
            if (!read_option_value(argc, argv, &i, &value)) {
                fprintf(stderr, "--revision-pin requires a value\n");
                exit(2);
            }
            free_and_replace(&fs->revision_pin, value);
        } else if (strncmp(arg, "--page-size=", 12) == 0) {
            fs->page_size = parse_page_size(arg + 12);
        } else if (strcmp(arg, "--page-size") == 0) {
            if (!read_option_value(argc, argv, &i, &value)) {
                fprintf(stderr, "--page-size requires a value\n");
                exit(2);
            }
            fs->page_size = parse_page_size(value);
        } else if (strncmp(arg, "--materializer=", 15) == 0) {
            free_and_replace(&fs->materializer, arg + 15);
        } else if (strcmp(arg, "--materializer") == 0) {
            if (!read_option_value(argc, argv, &i, &value)) {
                fprintf(stderr, "--materializer requires a value\n");
                exit(2);
            }
            free_and_replace(&fs->materializer, value);
        } else if (strncmp(arg, "--user-agent=", 13) == 0) {
            free_and_replace(&fs->user_agent, arg + 13);
        } else if (strcmp(arg, "--user-agent") == 0) {
            if (!read_option_value(argc, argv, &i, &value)) {
                fprintf(stderr, "--user-agent requires a value\n");
                exit(2);
            }
            free_and_replace(&fs->user_agent, value);
        } else {
            fuse_argv[fuse_argc++] = argv[i];
        }
    }

    fuse_argv[fuse_argc++] = "-o";
    fuse_argv[fuse_argc++] = mount_opts;
    fuse_argv[fuse_argc] = NULL;

    *fuse_argc_out = fuse_argc;
    *fuse_argv_out = fuse_argv;
}

static void free_fs(struct wd_fs *fs) {
    pthread_mutex_destroy(&fs->materialize_mu);
    free(fs->backing_root);
    free(fs->materializer);
    free(fs->incoming_index);
    free(fs->revision_pin);
    free(fs->user_agent);
}

int main(int argc, char **argv) {
    struct fuse_operations ops = {
        .init = mirror_init,
        .destroy = mirror_destroy,
        .getattr = mirror_getattr,
        .readlink = mirror_readlink,
        .access = mirror_access,
        .readdir = mirror_readdir,
        .open = mirror_open,
        .read = mirror_read,
        .release = mirror_release,
        .statfs = mirror_statfs,
    };
    struct wd_fs fs = {
        .backing_root = NULL,
        .materializer = xstrdup(WD_FUSE_DEFAULT_MATERIALIZER),
        .incoming_index = NULL,
        .revision_pin = NULL,
        .user_agent = xstrdup("wd-fuse/0.1 (+https://www.wikidata.org/wiki/Wikidata:Data_access)"),
        .page_size = 256,
    };
    char **fuse_argv = NULL;
    int fuse_argc = 0;
    int err;

    if (pthread_mutex_init(&fs.materialize_mu, NULL) != 0) {
        perror("pthread_mutex_init");
        return 1;
    }

    parse_args(argc, argv, &fs, &fuse_argc, &fuse_argv);

    if (fs.backing_root == NULL) {
        fs.backing_root = default_cache_root();
    }

    err = ensure_root_scaffold(&fs);
    if (err != 0) {
        fprintf(stderr, "failed to initialize backing root %s: %s\n", fs.backing_root, strerror(-err));
        free(fuse_argv[fuse_argc - 1]);
        free(fuse_argv);
        free_fs(&fs);
        return 1;
    }

    fprintf(stderr, "wd-fuse: cache root: %s\n", fs.backing_root);

    err = fuse_main(fuse_argc, fuse_argv, &ops, &fs);

    free(fuse_argv[fuse_argc - 1]);
    free(fuse_argv);
    free_fs(&fs);
    return err == 0 ? 0 : 1;
}
