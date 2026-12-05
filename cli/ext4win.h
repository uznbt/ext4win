#ifndef EXT4WIN_CLI_H
#define EXT4WIN_CLI_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "blockdev.h"
#include "ext4_core.h"

#define CLI_PATH_MAX 4096
#define CLI_MAX_POS  24

typedef struct {
    bool     force;
    bool     allow_unverified;
    bool     check_write;
    bool     long_list;
    bool     no_verify;
    bool     offset_set;
    bool     size_set;
    uint64_t offset;
    uint64_t size;
    int      depth;
    bool     depth_set;
} cli_options_t;

typedef enum {
    SRC_IMAGE = 0,
    SRC_PARTITION,
    SRC_RAW,
    SRC_DISK
} cli_source_kind_t;

typedef struct {
    cli_source_kind_t kind;
    char              path[CLI_PATH_MAX];
    uint64_t          offset;
    uint64_t          size;
    int               disk_number;
    int               partition_number;
    bool              physical;
    char              label[80];
} cli_source_t;

typedef struct {
    cli_source_t    src;
    cli_device_t   *dev;
    ext4_fs_t       fs;
    bool            mounted;
    bool            writable;
} cli_app_t;

extern const char *g_cli_name;

/* common.c */
int  cli_parse_u64(const char *text, uint64_t *out);
FILE *cli_fopen_utf8(const char *path, const char *mode);
int  cli_mkdir_utf8(const char *path);
const char *cli_ext4_error(int err);
const char *cli_ext4_error_hint(int err);
int  cli_fail_ext4(const char *what, int err);
int  cli_source_parse(const char *spec, const cli_options_t *opt,
                      cli_source_t *out, char *err, size_t err_size);
const char *cli_source_describe(const cli_source_t *src, char *buf, size_t size);
int  cli_open_app(cli_app_t *app, const char *spec, const cli_options_t *opt,
                  bool writable, char *err, size_t err_size);
int  cli_close_app(cli_app_t *app);
uint64_t cli_inode_size(const ext4_inode_t *inode);
uint64_t cli_inode_blocks(const ext4_inode_t *inode);
uint64_t cli_inode_uid(const ext4_inode_t *inode);
uint64_t cli_inode_gid(const ext4_inode_t *inode);
void cli_mode_string(uint16_t mode, char out[11]);
const char *cli_file_type_name(uint8_t type);
void cli_format_time(uint32_t ts, char *out, size_t size);
void cli_human_size(uint64_t bytes, char *out, size_t size_out);
const char *cli_path_arg(const char *path);

/* readcmd.c */
int cli_cmd_info(int argc, char **argv, const cli_options_t *opt);
int cli_cmd_partitions(int argc, char **argv, const cli_options_t *opt);
int cli_cmd_doctor(int argc, char **argv, const cli_options_t *opt);
int cli_cmd_ls(int argc, char **argv, const cli_options_t *opt);
int cli_cmd_cat(int argc, char **argv, const cli_options_t *opt);
int cli_cmd_stat(int argc, char **argv, const cli_options_t *opt);
int cli_cmd_tree(int argc, char **argv, const cli_options_t *opt);
int cli_cmd_extract(int argc, char **argv, const cli_options_t *opt);
int cli_cmd_readlink(int argc, char **argv, const cli_options_t *opt);
int cli_cmd_recover(int argc, char **argv, const cli_options_t *opt);

/* writecmd.c */
int cli_cmd_mkdir(int argc, char **argv, const cli_options_t *opt);
int cli_cmd_put(int argc, char **argv, const cli_options_t *opt);
int cli_cmd_rm(int argc, char **argv, const cli_options_t *opt);
int cli_cmd_mv(int argc, char **argv, const cli_options_t *opt);
int cli_cmd_link(int argc, char **argv, const cli_options_t *opt);
int cli_cmd_symlink(int argc, char **argv, const cli_options_t *opt);
int cli_cmd_setlabel(int argc, char **argv, const cli_options_t *opt);
int cli_cmd_truncate(int argc, char **argv, const cli_options_t *opt);
int cli_cmd_write(int argc, char **argv, const cli_options_t *opt);

#endif /* EXT4WIN_CLI_H */
