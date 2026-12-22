#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <stdbool.h>
#include <stdint.h>
#include <inttypes.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <io.h>
#include <windows.h>
#else
#include <time.h>
#endif

#include "util.h"
#include "iomanX_port.h"
#include "hl.h"

unsigned int total_sectors = 0;

typedef struct
{
    int setup;
    char mount_point[256];
    int mount;
    char path[256]; /* "/" when root; not `/'-terminated */
} context_t;

enum requirements {
    no_req = 0,
    need_device = 1,    /* device should be selected */
    need_no_device = 2, /* device should not be selected */
    need_mount = 4,     /* partition should be mounted */
    need_no_mount = 8,  /* partition should not be mounted */
};
static int check_requirements(context_t *ctx, enum requirements req)
{
    if ((req & need_device) && !ctx->setup) {
        fputs("(!) No device selected; use `device' command.\n", stderr);
        return (0);
    }
    if ((req & need_no_device) && ctx->setup) {
        fputs("(!) Device already selected; restart first.\n", stderr);
        return (0);
    }
    if ((req & need_mount) && !ctx->mount) {
        fputs("(!) No partition mounted; use `mount' command.\n", stderr);
        return (0);
    }
    if ((req & need_no_mount) && ctx->mount) {
        fputs("(!) Partition already mounted; use `umount' first.\n", stderr);
        return (0);
    }
    return (1);
}

#ifdef NEED_GETLINE
static ssize_t getline(char **lineptr, size_t *capacity, FILE *stream)
{
    size_t length = 0;
    int c;

    while ((c = fgetc(stream)) != EOF) {
        if (length + 1 >= *capacity) {
            if (*capacity > SIZE_MAX / 2) {
                errno = ENOMEM;
                return -1;
            }
            size_t next_capacity = *capacity ? *capacity * 2 : 128;
            char *buffer = realloc(*lineptr, next_capacity);
            if (!buffer)
                return -1;
            *lineptr = buffer;
            *capacity = next_capacity;
        }
        (*lineptr)[length++] = (char)c;
        if (c == '\n')
            break;
    }

    if (length == 0)
        return -1;
    (*lineptr)[length] = '\0';
    return (ssize_t)length;
}
#endif

static int shell_loop(FILE *in, FILE *out, FILE *err,
                      int (*process)(void *data, int argc, char *argv[]),
                      void *data)
{

    char prompt[256] = {"> "};
    char *line = NULL;
    size_t len = 0;

    while (true) {
        fputs(prompt, err);
        if (getline(&line, &len, in) < 0 || !strncmp(line, "exit", 4)
            || !strncmp(line, "quit", 4) || !strncmp(line, "bye", 3))
            break;
        char *tokens[256];
        size_t count;
        int result = parse_line(line, &tokens, sizeof(tokens) / sizeof(tokens[0]), &count);
        if (result >= 0) {
            errno = 0; /* reset */
            result = (*process)(data, count, tokens);
            if (result != 0) { /* probably operation has failed */
                fprintf(err, "(!) Exit code is %d", result);
                if (errno != 0)
                    fprintf(err, "; errno %d (%s).\n", errno, strerror(-errno));
                else
                    fprintf(err, ".\n");
            }
        } else
            fputs("(!) Unable to parse command line.\n", err);

        /* update prompt */
        context_t *ctx = (context_t *)data;
        if (ctx->setup) {
            if (ctx->mount)
                sprintf(prompt, "%s:%s# ", strchr(ctx->mount_point, ':') + 1, ctx->path);
            else
                sprintf(prompt, "# ");
        }
    }
    free(line);
    return (0);
}

static int do_lcd(context_t *ctx, int argc, char *argv[])
{
    if (argc == 1) { /* display local working dir */
        char buf[256];
        if (getcwd(buf, sizeof(buf))) {
            printf("%s\n", buf);
            return (0);
        }
        return (-1);
    } else
        /* chdir would set errno on error */
        return (chdir(argv[1]));
}
static int do_df64(context_t *ctx, int argc, char *argv[])
{
    iox_stat_t stat;
    int result = iomanX_getstat(ctx->mount_point, &stat);
    if (result < 0)
        return result;
    int zone_size = iomanX_devctl("pfs0:", PDIOC_ZONESZ, NULL, 0, NULL, 0);
    int free_zones = iomanX_devctl("pfs0:", PDIOC_ZONEFREE, NULL, 0, NULL, 0);
    uint64_t sectors = ((uint64_t)stat.private_2 << 32) | stat.private_1;
    uint64_t overhead = (uint64_t)stat.private_0 * 4 + 8192;
    if (zone_size <= 0 || free_zones < 0 || sectors <= overhead)
        return -EIO;
    uint64_t total = (sectors - overhead) * 512;
    uint64_t available = (uint64_t)zone_size * (uint64_t)free_zones;
    if (available > total)
        return -EIO;
    printf("PFS_SPACE_V1 %" PRIu64 " %" PRIu64 "\n", total, available);
    return 0;
}

static int do_df(context_t *ctx, int argc, char *argv[])
{
    char tmp[256];
    if (!ctx->mount) { /* not mounted */
        strcpy(tmp, "hdd0:");
        unsigned int used_sectors = 0;
        int result;
        iox_dirent_t dirent;
        int dh = iomanX_dopen(tmp);
        if (dh < 0) {
            fprintf(stderr, "(!) Unable to open %s: %s.\n", tmp, strerror(-dh));
            return (dh);
        }
        while ((result = iomanX_dread(dh, &dirent)) && result != -1) {
            if (dirent.stat.mode != 0x0000 && dirent.stat.attr == 0) {
                used_sectors += dirent.stat.private_1;
            }
        }
        iomanX_close(dh);
        unsigned int free_sectors = total_sectors + 1 - used_sectors;

        printf("Device                               Size    Used   Avail Capacity\n");
        printf("%s                             %4uGiB %4uGiB %4uGiB   %3u%%\n",
               tmp,
               (total_sectors + 1) / (2048 * 1024),
               used_sectors / (2048 * 1024),
               free_sectors / (2048 * 1024),
               (used_sectors * 100) / (total_sectors + 1));
    } else { /* mounted ctx->mount*/
        iox_stat_t stat;
        int dh = iomanX_getstat(ctx->mount_point, &stat);
        if (dh < 0) {
            fprintf(stderr, "(!) Unable to get stats for %s: %s.\n", ctx->mount_point, strerror(-dh));
            return (dh);
        }
        unsigned int total_pfs_sectors = stat.private_1 - stat.private_0 * 4 - 4 * 1024 * 2; /* 4 MiB for main header, 2 KiB for each subpartition */

        strcpy(tmp, "pfs0:");
        unsigned int frsize = iomanX_devctl(tmp, PDIOC_ZONESZ, NULL, 0, NULL, 0);
        unsigned int bavail = iomanX_devctl(tmp, PDIOC_ZONEFREE, NULL, 0, NULL, 0);
        unsigned int free_sectors = frsize * bavail / 512; /* 512 bytes per sector */
        printf("Device                               Size    Used   Avail Capacity\n");
        if (total_pfs_sectors / 2048 < 10000) {
            printf("%32s  %4uMiB %4uMiB %4uMiB   %3u%%\n",
                   ctx->mount_point + 5,
                   total_pfs_sectors / 2048,
                   (total_pfs_sectors - free_sectors) / 2048,
                   free_sectors / 2048,
                   ((total_pfs_sectors - free_sectors) * 100) / total_pfs_sectors);
        } else {
            printf("%32s  %4uGiB %4uGiB %4uGiB   %3u%%\n",
                   ctx->mount_point + 5,
                   total_pfs_sectors / (2048 * 1024),
                   (total_pfs_sectors - free_sectors) / (2048 * 1024),
                   free_sectors / (2048 * 1024),
                   ((total_pfs_sectors - free_sectors) * 100) / total_pfs_sectors);
        }
    }
    return (0);
}

/* where (image of) PS2 HDD is; in fake_sdk/atad.c */
extern void set_atad_device_path(const char *path);

static int do_device(context_t *ctx, int argc, char *argv[])
{
    set_atad_device_path(argv[1]);

    static const char *apa_args[] =
        {
            "ps2hdd.irx",
            NULL};

    /* mandatory */
    int result = _init_apa(1, (char **)apa_args);
    if (result < 0) {
        fprintf(stderr, "(!) init_apa: failed with %d (%s)\n", result,
                strerror(-result));
        exit(1);
    }

    static const char *pfs_args[] =
        {
            "pfs.irx",
            "-m", "1",
            "-o", "1",
            "-n", "10",
            NULL};

    /* mandatory */
    result = _init_pfs(7, (char **)pfs_args);
    if (result < 0) {
        fprintf(stderr, "(!) init_pfs: failed with %d (%s)\n", result,
                strerror(-result));
        exit(1);
    }

    /* mandatory */
    result = _init_hdlfs(0, NULL);
    if (result < 0) {
        fprintf(stderr, "(!) init_hdlfs: failed with %d (%s)\n", result,
                strerror(-result));
        exit(1);
    }
    ctx->setup = 1;
    total_sectors = iomanX_devctl("hdd0:", HDIOC_TOTALSECTOR, NULL, 0, NULL, 0);
    do_df(ctx, 0, NULL); /* display free space on partition */
    return (0);
}

static int do_initialize(context_t *ctx, int argc, char *argv[])
{
    if (argc == 1) {
        fprintf(stdout, "Use: initialize yes to create APA partitioning.\n");
        return (0);
    } else {
        int result = iomanX_format("hdd0:", NULL, NULL, 0);
        if (result >= 0) {
            result = mkpfs("__net");
            mkpfs("__system");
            mkpfs("__sysconf");
            mkpfs("__common");
        }
        if (result < 0)
            fprintf(stderr, "(!) format: %s.\n", strerror(-result));
        total_sectors = iomanX_devctl("hdd0:", HDIOC_TOTALSECTOR, NULL, 0, NULL, 0);
        do_df(ctx, 0, NULL); /* display free space on partition */
        return (result);
    }
}

/*
static int do_mkpfs(context_t *ctx, int argc, char *argv[])
{
#define PFS_ZONE_SIZE 8192
#define PFS_FRAGMENT 0x00000000
    int format_arg[] = {PFS_ZONE_SIZE, 0x2d66, PFS_FRAGMENT};

    char tmp[256];
    strcpy(tmp, "hdd0:");
    strcat(tmp, argv[1]);
    int result =
        iomanX_format("pfs:", tmp, (void *)&format_arg, sizeof(format_arg));
    if (result < 0)
        fprintf(stderr, "(!) %s: %s.\n", tmp, strerror(-result));
    return (result);
}
*/

/* PFS, CFS, HDL, REISER, EXT2, EXT2SWAP, MBR */

static int do_mkpart(context_t *ctx, int arg, char *argv[])
{

    static char *sizesString[13] = {
        "8M",
        "16M",
        "32M",
        "64M",
        "128M",
        "256M",
        "512M",
        "1G",
        "2G",
        "4G",
        "8G",
        "16G",
        "32G",
    };

    static unsigned int sizesMB[13] = {
        8,
        16,
        32,
        64,
        128,
        256,
        512,
        1024,
        2048,
        4096,
        8192,
        16384,
        32768,
    };

    static char *fsType[7] = {
        "MBR",
        "EXT2SWAP",
        "EXT2",
        "REISER",
        "PFS",
        "CFS",
        "HDL",
    };

    static const size_t SIZES_COUNT = sizeof(sizesMB) / sizeof(sizesMB[0]);
    static const size_t FS_TYPE_COUNT = sizeof(fsType) / sizeof(fsType[0]);

    unsigned int size_in_mb = 0;

    char tmp[128];
    char openString[32 + 5];
    char part_type[9];
    int i = (int)SIZES_COUNT;
    int result = -1;
    int partfd = 0;

    sprintf(openString, "hdd0:%s", argv[1]);
    openString[32 + 5 - 1] = '\0';
    partfd = iomanX_open(openString, FIO_O_RDONLY);
    if (partfd != -2) // partition already exists+
    {
        iomanX_close(partfd);
        printf("%s: partition already exists.\n", argv[1]);
        return (-1);
    }

    if (argv[2][strlen(argv[2]) - 1] == 'M') {
        argv[2][strlen(argv[2]) - 1] = '\0';
        size_in_mb = strtoul(argv[2], NULL, 10);
    } else if (argv[2][strlen(argv[2]) - 1] == 'G') {
        argv[2][strlen(argv[2]) - 1] = '\0';
        size_in_mb = strtoul(argv[2], NULL, 10) * 1024;
    } else {
        fprintf(stderr, "%s: Partition size should end with literal M or G.\n", argv[2]);
        return (-1);
    }
    for (size_t j = 0; j <= FS_TYPE_COUNT; j++) {
        if (j == FS_TYPE_COUNT) {
            fprintf(stderr, "%s: wrong fs type. Acceptable fs types: {PFS, CFS, HDL, REISER, EXT2, EXT2SWAP, MBR}.\n", argv[3]);
            return (-1);
        } else if (strcmp(argv[3], fsType[j]) == 0) {
            sprintf(part_type, "%s", fsType[j]);
            break;
        }
    }

    while (result < 0 && i > 0) { // create main partition
        i--;
        if (sizesMB[i] <= size_in_mb) {
            sprintf(tmp, "hdd0:%s,,,%s,%s", argv[1], sizesString[i], part_type);

            partfd = iomanX_open(tmp, FIO_O_RDWR | FIO_O_CREAT);
            if (partfd >= 0) {
                printf("Main partition of %s created.\n", sizesString[i]);
                size_in_mb = size_in_mb - sizesMB[i];
                result = partfd;
            }
        }
    }

    if (result < 0) { // unable to create main partition (size too small)
        fprintf(stderr, "%s: too small partition size.\n", argv[2]);
        return (-1);
    }
    int j = i; // limit sub partition max size
    if (partfd >= 0) {
        while (size_in_mb > 0 && j >= 0) {
            if (sizesMB[j] <= size_in_mb) {
                if (iomanX_ioctl2(partfd, HIOCADDSUB, sizesString[j], strlen(sizesString[j]) + 1, NULL, 0) >= 0) {
                    printf("Sub partition of %s created.\n", sizesString[j]);
                    size_in_mb = size_in_mb - sizesMB[j];
                } else
                    j--;
            } else
                j--;
        }
    }

    if (result >= 0) {
        (void)iomanX_close(partfd), result = 0;
        if (result >= 0)
            if (strncmp(part_type, "PFS", 3) == 0)
                result = mkpfs(argv[1]);
    }

    if (result < 0)
        fprintf(stderr, "(!) %s: %s.\n", argv[1], strerror(-result));
    return (result);
}

static int do_ls(context_t *ctx, int argc, char *argv[])
{
    int lsmode = 0;
    if (argc > 1)
        if (!strncmp(argv[1], "-l", 2))
            lsmode = 1;

    if (!ctx->mount) {               /* no mount: list partitions */
        int result = lspart(lsmode); /* in hl.c */
        if (result < 0)
            fprintf(stderr, "(!) lspart: %s.\n", strerror(-result));
        return (result);
    } else { /* list objects in current directory */
        char dir_path[256];
        strcpy(dir_path, "pfs0:");
        strcat(dir_path, ctx->path);
        int dh = iomanX_dopen(dir_path);
        if (dh >= 0) {                    /* dopen successful */
            list_dir_objects(dh, lsmode); /* in hl.c */
            (void)iomanX_close(dh);
            return (0);
        } else {
            fprintf(stderr, "(!) ls: %s\n", strerror(-dh));
            return (dh);
        }
    }
}

static int do_mount(context_t *ctx, int argc, char *argv[])
{
    strcpy(ctx->mount_point, "hdd0:");
    strcat(ctx->mount_point, argv[1]);
    int result = iomanX_mount("pfs0:", ctx->mount_point, 0, NULL, 0);
    if (result >= 0) {
        ctx->mount = 1;
        /* Each partition has its own root; do not retain the previous mount's cwd. */
        strcpy(ctx->path, "/");
        return (0);
    } else {
        fprintf(stderr, "(!) %s: %s.\n", ctx->mount_point, strerror(-result));
        return (result);
    }
}

static int do_umount(context_t *ctx, int argc, char *argv[])
{
    int result = iomanX_umount("pfs0:");
    if (result >= 0) {
        ctx->mount = 0;
        return (0);
    } else {
        fprintf(stderr, "(!) umount: %s.\n", strerror(-result));
        return (result);
    }
}

static int do_pwd(context_t *ctx, int argc, char *argv[])
{
    fprintf(stdout, "%s\n", ctx->path);
    return (0);
}

static int do_cd(context_t *ctx, int argc, char *argv[])
{
    char backup[256];
    strcpy(backup, ctx->path);
    if (!strcmp(argv[1], "/")) /* root */
        strcpy(ctx->path, "/");
    else if (!strcmp(argv[1], "..") || !strcmp(argv[1], "../")) { /* parent */
        char *slash = strrchr(ctx->path, '/');
        if (slash != ctx->path)
            *slash = '\0';
        else
            ctx->path[1] = '\0'; /* return to root dir */
    } else if (argv[1][0] == '/')
        /* absolute */
        strcpy(ctx->path, argv[1]);
    else { /* relative */
        if (strlen(ctx->path) > 1)
            strcat(ctx->path, "/");
        strcat(ctx->path, argv[1]);
    }

    char tmp[256];
    strcpy(tmp, "pfs0:");
    strcat(tmp, ctx->path);
    int result = iomanX_chdir(tmp);
    if (result < 0) { /* error */
        fprintf(stderr, "(!) %s: %s.\n", tmp, strerror(-result));
        strcpy(ctx->path, backup); /* rollback */
    }
    return (result);
}

static int do_mkdir(context_t *ctx, int argc, char *argv[])
{
    char tmp[256];
    strcpy(tmp, "pfs0:");
    strcat(tmp, ctx->path);
    if (tmp[strlen(tmp) - 1] != '/')
        strcat(tmp, "/");
    strcat(tmp, argv[1]);
    int result = iomanX_mkdir(tmp, 0777);
    if (result < 0)
        fprintf(stderr, "(!) %s: %s.\n", tmp, strerror(-result));
    return (result);
}

static int do_rmdir(context_t *ctx, int argc, char *argv[])
{
    char tmp[256];
    strcpy(tmp, "pfs0:");
    strcat(tmp, ctx->path);
    if (tmp[strlen(tmp) - 1] != '/')
        strcat(tmp, "/");
    strcat(tmp, argv[1]);
    int result = iomanX_rmdir(tmp);
    if (result < 0)
        fprintf(stderr, "(!) %s: %s.\n", tmp, strerror(-result));
    return (result);
}

extern void pfs_gameid(const char *directory, const char *argument);
extern void pfs_discinfo(const char *directory, const char *argument);

static int do_discinfo(context_t *ctx, int argc, char *argv[])
{
    (void)argc;
    pfs_discinfo(ctx->path, argv[1]);
    return 0;
}

static int do_gameid(context_t *ctx, int argc, char *argv[])
{
    (void)argc;
    pfs_gameid(ctx->path, argv[1]);
    return 0;
}

static int do_get(context_t *ctx, int argc, char *argv[])
{
    int result = 0;
    char tmp[256];
    strcpy(tmp, "pfs0:");
    strcat(tmp, ctx->path);
    if (tmp[strlen(tmp) - 1] != '/')
        strcat(tmp, "/");
    strcat(tmp, argv[1]);

    int in = iomanX_open(tmp, FIO_O_RDONLY);
    if (in >= 0) {
        int out = open(argv[1], O_CREAT | O_WRONLY |
#ifdef O_BINARY
                                    O_BINARY
#else
                                    0
#endif
                       ,
                       0664);
        if (out != -1) {
            char buf[4096];
            ssize_t len;
            while ((len = iomanX_read(in, buf, sizeof(buf))) > 0) {
                result = write(out, buf, len);
                if (result != len) {
                    perror(argv[1]);
                    result = -1;
                    break;
                }
            }
            result = close(out);
        } else
            perror(argv[1]), result = -1;
        iomanX_close(in);
    } else
        fprintf(stderr, "(!) %s: %s.\n", tmp, strerror(-in)), result = in;
    return (result);
}

static uint64_t progress_millis(void)
{
#ifdef _WIN32
    return GetTickCount64();
#else
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
#endif
}

static void put_progress(const char *event, uint64_t done, uint64_t total, uint64_t started_ms)
{
#ifdef _WIN32
    int terminal = _isatty(_fileno(stdout));
#else
    int terminal = isatty(fileno(stdout));
#endif
    if (terminal) {
        int finished = strcmp(event, "PFS_DONE") == 0;
        int failed = strcmp(event, "PFS_ERROR") == 0;
        unsigned int percent = total ? (unsigned int)((long double)done / total * 100) : 0;
        /* Only a successful close completes the transfer, including empty files. */
        percent = finished ? 100 : (percent > 99 ? 99 : percent);
        uint64_t elapsed_ms = progress_millis() - started_ms;
        /* Average throughput for this file, in decimal megabytes per second. */
        double mb_per_second = elapsed_ms ? (double)done / elapsed_ms / 1000.0 : 0.0;
        printf("\rTransfer: %3u%% | %10.2f MB/s%s", percent, mb_per_second,
               failed ? " (failed)\n" : (finished ? "\n" : ""));
    } else {
        /* Preserve the line protocol consumed by GUI callers over pipes. */
        printf("\n%s %" PRIu64 " %" PRIu64 "\n", event, done, total);
    }
    fflush(stdout);
}

static int do_put(context_t *ctx, int argc, char *argv[])
{
    int result = 0;
    uint64_t started_ms = progress_millis();
    char tmp[256];
    strcpy(tmp, "pfs0:");
    strcat(tmp, ctx->path);
    if (tmp[strlen(tmp) - 1] != '/')
        strcat(tmp, "/");
    strcat(tmp, argv[1]);

    int in = open(argv[1], O_RDONLY |
#ifdef O_BINARY
                               O_BINARY
#else
                               0
#endif
    );
    if (in != -1) {
#ifdef _WIN32
        struct _stat64 info;
        int stat_result = _fstat64(in, &info);
#else
        struct stat info;
        int stat_result = fstat(in, &info);
#endif
        if (stat_result != 0 || info.st_size < 0) {
            perror(argv[1]);
            close(in);
            put_progress("PFS_ERROR", 0, 0, started_ms);
            return -1;
        }
        uint64_t total = (uint64_t)info.st_size, done = 0;
        int out = iomanX_open(tmp, FIO_O_WRONLY | FIO_O_CREAT, 0666);
        if (out >= 0) {
            char buf[8 * 4096]; /* bigger buffer performs better via network */
            ssize_t len;
            uint64_t last_report = progress_millis();
            put_progress("PFS_PROGRESS", 0, total, started_ms);
            while ((len = read(in, buf, sizeof(buf))) > 0) {
                result = iomanX_write(out, buf, len);
                if (result != len) {
                    if (result < 0)
                        fprintf(stderr, "(!) %s: %s.\n", tmp, strerror(-result));
                    else
                        fprintf(stderr, "(!) %s: wrote %d bytes instead of %lu.\n", tmp,
                                result, len);
                    result = -1;
                    break;
                }
                done += (uint64_t)result;
                result = 0;
                uint64_t now = progress_millis();
                if (now - last_report >= 150) {
                    put_progress("PFS_PROGRESS", done, total, started_ms);
                    last_report = now;
                }
            }
            if (len < 0) {
                perror(argv[1]);
                result = -1;
            }
            int close_result = iomanX_close(out);
            if (close_result < 0) {
                fprintf(stderr, "(!) close %s: %s.\n", tmp, strerror(-close_result));
                result = close_result;
            }
            if (result == 0 && done != total) {
                fprintf(stderr, "(!) Source size changed during put.\n");
                result = -1;
            }
            put_progress(result == 0 ? "PFS_DONE" : "PFS_ERROR", done, total, started_ms);
        } else
            fprintf(stderr, "(!) %s: %s.\n", tmp, strerror(-out)), result = out,
                put_progress("PFS_ERROR", 0, total, started_ms);
        (void)close(in);
    } else
        perror(argv[1]), result = -1, put_progress("PFS_ERROR", 0, 0, started_ms);
    return (result);
}

static int do_rm(context_t *ctx, int argc, char *argv[])
{
    char tmp[256];
    strcpy(tmp, "pfs0:");
    strcat(tmp, ctx->path);
    if (tmp[strlen(tmp) - 1] != '/')
        strcat(tmp, "/");
    strcat(tmp, argv[1]);
    int result = iomanX_remove(tmp);
    if (result < 0)
        fprintf(stderr, "(!) %s: %s.\n", tmp, strerror(-result));
    return (result);
}

static int do_rename(context_t *ctx, int argc, char *argv[])
{
    char tmp[1024 + sizeof("pfs0:")];
    int length;

    if (!ctx->mount)
        length = snprintf(tmp, sizeof(tmp), "hdd0:%s", argv[1]);
    else
        length = snprintf(tmp, sizeof(tmp), "pfs0:%s%s%s", ctx->path,
                          strcmp(ctx->path, "/") == 0 ? "" : "/", argv[1]);
    if (length < 0 || (size_t)length >= sizeof(tmp)) {
        fprintf(stderr, "(!) %s.\n", strerror(ENAMETOOLONG));
        return -ENAMETOOLONG;
    }
    int result = iomanX_rename(tmp, argv[2]);
    if (result < 0)
        fprintf(stderr, "(!) %s: %s.\n", tmp, strerror(-result));
    return (result);
}

static int do_rmpart(context_t *ctx, int argc, char *argv[])
{
    char tmp[256];
    strcpy(tmp, "hdd0:");
    strcat(tmp, argv[1]);
    int result = iomanX_remove(tmp);
    if (result < 0)
        fprintf(stderr, "(!) %s: %s.\n", tmp, strerror(-result));
    return (result);
}

static int do_help(context_t *ctx, int argc, char *argv[])
{
    fputs(
        "~Command List~\n"
        "lcd [path] - print/change the local working directory\n"
        "device <device> - use this PS2 HDD;\n"
        "initialize - blank and create APA/PFS on a new PS2 HDD (destructive);\n"
        "mkpart <part_name> <size> <fstype> - create a new PFS formatted partition;\n"
        "\tSize must end with M or G literal (like 384M or 3G);\n"
        "\tAcceptable fs types: {PFS, CFS, HDL, REISER, EXT2, EXT2SWAP, MBR};\n"
        "\tOnly fs type PFS will format partition, other partitions should be formatted by another utilities;\n"
        "mount <part_name> - mount a partition;\n"
        "umount - un-mount a partition;\n"
        "ls [-l] - no mount: list partitions; mount: list files/dirs; -l: verbose list;\n"
        "rename <curr_name> <new_name> - no mount: rename partition; mount: rename a file/dir.\n"
        "mkdir <dir_name> - create a new directory;\n"
        "rmdir <dir_name> - delete an existing empty directory;\n"
        "pwd - print current PS2 HDD directory;\n"
        "cd <dir_name> - change directory;\n"
        "get <file_name> - copy file from PS2 HDD to current dir;\n"
        "put <file_name> - copy file from current dir to PS2 HDD;\n"
        "\tfile name must not contain a path;\n"
        "rm <file_name> - delete a file;\n"
        "rename <curr_name> <new_name> - rename a file/dir/partition.\n"
        "rmpart <part_name> - remove partition (destructive).\n"
        "df - no mount: display free space on the whole HDD; mount: display free space on partition.\n"
        "gameid NAME - reads a PlayStation Game ID from a PFS BIN, CUE or POPS VCD.\n"
        "discinfo NAME - reads ISO9660 metadata from a mounted BIN, CUE or POPS VCD.\n"
        "df64 - mounted partition: exact total and available bytes (PFS_SPACE_V1).\n"
        "exit/quit/bye - exits the program. (Do this before you unplug your HDD)\n",
        stderr);
    return (0);
}

static int exec(void *data, int argc, char *argv[])
{
    if (argc == 0)
        return (0);

    struct command
    {
        const char *name;
        int args;
        enum requirements req;
        int (*process)(context_t *ctx, int argc, char *argv[]);
    };
    static const struct command CMD[] = {
        {"lcd", 0, no_req, &do_lcd},
        {"lcd", 1, no_req, &do_lcd},
        {"device", 1, need_no_device, &do_device},
        {"initialize", 0, need_device + need_no_mount, &do_initialize},
        {"initialize", 1, need_device + need_no_mount, &do_initialize},
        {"mkpart", 3, need_device, &do_mkpart},
        /* {"mkpfs", 1, need_device, &do_mkpfs}, */
        {"mount", 1, need_device + need_no_mount, &do_mount},
        {"umount", 0, need_device + need_mount, &do_umount},
        {"ls", 0, need_device, &do_ls},
        {"ls", 1, need_device, &do_ls},
        {"mkdir", 1, need_device + need_mount, &do_mkdir},
        {"rmdir", 1, need_device + need_mount, &do_rmdir},
        {"pwd", 0, need_device + need_mount, &do_pwd},
        {"cd", 1, need_device + need_mount, &do_cd},
        {"gameid", 1, need_device + need_mount, &do_gameid},
        {"discinfo", 1, need_device + need_mount, &do_discinfo},
        {"get", 1, need_device + need_mount, &do_get},
        {"put", 1, need_device + need_mount, &do_put},
        {"rm", 1, need_device + need_mount, &do_rm},
        {"rmpart", 1, need_device, &do_rmpart},
        {"df", 0, need_device, &do_df},
        {"df64", 0, need_mount, &do_df64},
        {"rename", 2, need_device, &do_rename},
        {"help", 0, no_req, &do_help},
    };
    static const size_t CMD_COUNT = sizeof(CMD) / sizeof(CMD[0]);

    context_t *ctx = (context_t *)data;
    unsigned int i;
    for (i = 0; i < CMD_COUNT; ++i) {
        const struct command *cmd = CMD + i;
        if (!strcmp(argv[0], cmd->name) && cmd->args == argc - 1) {
            if (check_requirements(ctx, cmd->req))
                return ((*cmd->process)(ctx, argc, argv));
            else
                return (0);
        }
    }

    fprintf(stderr, "(!) %s: unknown command or bad number of arguments.\n",
            argv[0]);
    return (0);
}

int shell(FILE *in, FILE *out, FILE *err)
{
    extern void atad_close(void); /* fake_sdk/atad.c */
    context_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    strcpy(ctx.path, "/");

    fputs(
        "pfsshell for POSIX systems\n"
        "https://github.com/ps2homebrew/pfsshell\n"
        "\n"
        "This program uses pfs, apa, iomanX, \n"
        "code from ps2sdk (https://github.com/ps2dev/ps2sdk)\n"
        "\n"
        "Type \"help\" for a list of commands.\n"
        "\n",
        stderr);

    int result = shell_loop(in, out, err, &exec, &ctx);
    if (ctx.mount)
        do_umount(&ctx, 0, NULL);
    atad_close();
    return (result);
}
