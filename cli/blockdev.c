#if !defined(_WIN32)
#define _FILE_OFFSET_BITS 64
#define _POSIX_C_SOURCE 200809L
#endif

#include "blockdev.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <io.h>
#include <fcntl.h>
#include <sys/stat.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#if defined(__linux__)
#include <sys/ioctl.h>
#include <linux/fs.h>
#endif
#endif

struct cli_device {
    bool            raw;
    bool            writable;
    uint64_t        offset;
    uint64_t        size;
    uint64_t        disk_size;
    uint32_t        sector;
    ext4_blkdev_t   ext4;
    FILE           *fp;
    char            last_error[320];

#if defined(_WIN32)
    HANDLE          handle;
#else
    int             fd;
#endif
};

static void set_error(cli_device_t *dev, const char *message) {
    if (!dev) return;
    snprintf(dev->last_error, sizeof(dev->last_error), "%s", message);
}

bool cli_path_is_device(const char *path) {
    if (!path) return false;
#if defined(_WIN32)
    const char *p = path;
    if (p[0] == '\\' && p[1] == '\\' && p[2] == '.' && p[3] == '\\') {
        const char *name = p + 4;
        if (_strnicmp(name, "PhysicalDrive", 13) == 0) return true;
        if (_strnicmp(name, "Harddisk", 8) == 0) return true;
        if (_strnicmp(name, "Volume", 6) == 0) return true;
    }
    return false;
#else
    return strncmp(path, "/dev/", 5) == 0;
#endif
}

#if defined(_WIN32)
static wchar_t *utf8_to_wide(const char *text) {
    int needed = MultiByteToWideChar(CP_UTF8, 0, text, -1, NULL, 0);
    if (needed <= 0) return NULL;
    wchar_t *wide = (wchar_t *)malloc((size_t)needed * sizeof(wchar_t));
    if (!wide) return NULL;
    if (MultiByteToWideChar(CP_UTF8, 0, text, -1, wide, needed) <= 0) {
        free(wide);
        return NULL;
    }
    return wide;
}

static const char *win_error_hint(DWORD code) {
    switch (code) {
    case ERROR_ACCESS_DENIED:
        return "akses ditolak; jalankan terminal sebagai Administrator";
    case ERROR_SHARING_VIOLATION:
    case ERROR_LOCK_VIOLATION:
        return "device sedang dipakai proses lain; lepaskan drive letter volume";
    case ERROR_FILE_NOT_FOUND:
    case ERROR_PATH_NOT_FOUND:
    case ERROR_INVALID_DRIVE:
        return "device tidak ditemukan";
    default:
        return "kesalahan Windows";
    }
}
#endif

static void fill_ext4_callbacks(cli_device_t *dev);

int cli_device_open(cli_device_t **out, const char *path, bool writable,
                    uint64_t offset, uint64_t size,
                    char *err, size_t err_size) {
    if (!out || !path || !*path) {
        if (err && err_size) snprintf(err, err_size, "path device kosong");
        return CLI_DEV_ERR_INVAL;
    }
    *out = NULL;

    cli_device_t *dev = (cli_device_t *)calloc(1, sizeof(*dev));
    if (!dev) {
        if (err && err_size) snprintf(err, err_size, "kehabisan memori");
        return CLI_DEV_ERR_IO;
    }
    dev->writable = writable;
    dev->offset = offset;
    dev->size = size;
    dev->sector = 512;

    if (!cli_path_is_device(path)) {
        /* File image, termasuk container dengan offset partisi. */
        dev->fp = NULL;
#if defined(_WIN32)
        wchar_t *wide = utf8_to_wide(path);
        if (!wide) {
            if (err && err_size) snprintf(err, err_size, "path tidak valid: %s", path);
            free(dev);
            return CLI_DEV_ERR_INVAL;
        }
        dev->fp = _wfopen(wide, writable ? L"r+b" : L"rb");
        free(wide);
#else
        dev->fp = fopen(path, writable ? "r+b" : "rb");
#endif
        if (!dev->fp) {
            int saved = errno;
            if (err && err_size) {
                snprintf(err, err_size, "gagal membuka image %s: %s", path,
                         strerror(saved));
            }
            free(dev);
            return (saved == EACCES) ? CLI_DEV_ERR_ACCESS : CLI_DEV_ERR_NOTFOUND;
        }

        int64_t file_size = -1;
#if defined(_WIN32)
        if (_fseeki64(dev->fp, 0, SEEK_END) == 0) file_size = _ftelli64(dev->fp);
        _fseeki64(dev->fp, 0, SEEK_SET);
#else
        if (fseeko(dev->fp, 0, SEEK_END) == 0) file_size = (int64_t)ftello(dev->fp);
        fseeko(dev->fp, 0, SEEK_SET);
#endif
        if (file_size < 0) {
            if (err && err_size) snprintf(err, err_size, "gagal membaca ukuran image %s", path);
            fclose(dev->fp);
            free(dev);
            return CLI_DEV_ERR_IO;
        }
        dev->disk_size = (uint64_t)file_size;
        dev->size = size ? size : dev->disk_size - offset;
        if (offset > dev->disk_size || dev->size > dev->disk_size - offset) {
            if (err && err_size) {
                snprintf(err, err_size,
                         "offset/ukuran di luar image (offset=%llu size=%llu ukuran=%llu)",
                         (unsigned long long)offset, (unsigned long long)size,
                         (unsigned long long)dev->disk_size);
            }
            fclose(dev->fp);
            free(dev);
            return CLI_DEV_ERR_INVAL;
        }
        fill_ext4_callbacks(dev);
        *out = dev;
        return CLI_DEV_OK;
    }

    /* Device mentah. */
    dev->raw = true;
#if defined(_WIN32)
    wchar_t *wide = utf8_to_wide(path);
    if (!wide) {
        if (err && err_size) snprintf(err, err_size, "path device tidak valid: %s", path);
        free(dev);
        return CLI_DEV_ERR_INVAL;
    }
    DWORD access = GENERIC_READ | (writable ? GENERIC_WRITE : 0);
    dev->handle = CreateFileW(wide, access, FILE_SHARE_READ | FILE_SHARE_WRITE,
                              NULL, OPEN_EXISTING, 0, NULL);
    free(wide);
    if (dev->handle == INVALID_HANDLE_VALUE) {
        DWORD code = GetLastError();
        if (err && err_size) {
            snprintf(err, err_size, "gagal membuka %s: %s (error %lu)", path,
                     win_error_hint(code), (unsigned long)code);
        }
        free(dev);
        return (code == ERROR_ACCESS_DENIED || code == ERROR_SHARING_VIOLATION)
                   ? CLI_DEV_ERR_ACCESS : CLI_DEV_ERR_NOTFOUND;
    }

    LARGE_INTEGER li;
    if (GetFileSizeEx(dev->handle, &li) && li.QuadPart > 0) {
        dev->disk_size = (uint64_t)li.QuadPart;
    }
    if (dev->disk_size == 0) {
        /* IOCTL_DISK_GET_LENGTH_INFO */
        struct { LARGE_INTEGER Length; } length_info;
        DWORD returned = 0;
        if (DeviceIoControl(dev->handle, 0x0007405C, NULL, 0,
                            &length_info, sizeof(length_info), &returned, NULL) &&
            returned >= sizeof(length_info) && length_info.Length.QuadPart > 0) {
            dev->disk_size = (uint64_t)length_info.Length.QuadPart;
        }
    }
    {
        unsigned char geometry[256];
        DWORD returned = 0;
        if (DeviceIoControl(dev->handle, 0x000700A0, NULL, 0,
                            geometry, sizeof(geometry), &returned, NULL) &&
            returned >= 24) {
            DWORD bytes_per_sector = 0;
            memcpy(&bytes_per_sector, geometry + 20, sizeof(bytes_per_sector));
            if (bytes_per_sector == 512 || bytes_per_sector == 1024 ||
                bytes_per_sector == 2048 || bytes_per_sector == 4096) {
                dev->sector = bytes_per_sector;
            }
        }
    }
    if (dev->disk_size == 0) {
        if (err && err_size) snprintf(err, err_size, "ukuran device %s tidak diketahui", path);
        CloseHandle(dev->handle);
        free(dev);
        return CLI_DEV_ERR_IO;
    }
#else
    int flags = writable ? O_RDWR : O_RDONLY;
    dev->fd = open(path, flags);
    if (dev->fd < 0) {
        int saved = errno;
        if (err && err_size) snprintf(err, err_size, "gagal membuka %s: %s", path, strerror(saved));
        free(dev);
        return (saved == EACCES) ? CLI_DEV_ERR_ACCESS : CLI_DEV_ERR_NOTFOUND;
    }
    struct stat st;
    if (fstat(dev->fd, &st) == 0) {
        if (S_ISREG(st.st_mode)) {
            dev->disk_size = (uint64_t)st.st_size;
        }
#if defined(__linux__) && defined(BLKGETSIZE64)
        else if (S_ISBLK(st.st_mode)) {
            uint64_t bytes = 0;
            if (ioctl(dev->fd, BLKGETSIZE64, &bytes) == 0) dev->disk_size = bytes;
            unsigned long sector = 0;
            if (ioctl(dev->fd, BLKSSZGET, &sector) == 0 &&
                (sector == 512 || sector == 1024 || sector == 2048 || sector == 4096)) {
                dev->sector = (uint32_t)sector;
            }
        }
#endif
    }
    if (dev->disk_size == 0) {
        if (err && err_size) {
            snprintf(err, err_size,
                     "ukuran device %s tidak diketahui; gunakan raw:PATH:OFFSET:SIZE", path);
        }
        close(dev->fd);
        free(dev);
        return CLI_DEV_ERR_IO;
    }
#endif

    dev->size = size ? size : dev->disk_size - offset;
    if (offset > dev->disk_size || dev->size > dev->disk_size - offset) {
        if (err && err_size) {
            snprintf(err, err_size,
                     "offset/ukuran di luar device (offset=%llu size=%llu ukuran=%llu)",
                     (unsigned long long)offset, (unsigned long long)size,
                     (unsigned long long)dev->disk_size);
        }
#if defined(_WIN32)
        CloseHandle(dev->handle);
#else
        close(dev->fd);
#endif
        free(dev);
        return CLI_DEV_ERR_INVAL;
    }

    fill_ext4_callbacks(dev);
    *out = dev;
    return CLI_DEV_OK;
}

void cli_device_close(cli_device_t *dev) {
    if (!dev) return;
    if (dev->raw) {
#if defined(_WIN32)
        if (dev->handle && dev->handle != INVALID_HANDLE_VALUE) CloseHandle(dev->handle);
#else
        if (dev->fd >= 0) close(dev->fd);
#endif
    } else if (dev->fp) {
        fclose(dev->fp);
    }
    free(dev);
}

ext4_blkdev_t *cli_device_ext4(cli_device_t *dev) {
    return dev ? &dev->ext4 : NULL;
}

uint32_t cli_device_sector_size(const cli_device_t *dev) {
    return dev ? dev->sector : 512;
}

uint64_t cli_device_size(const cli_device_t *dev) {
    return dev ? dev->size : 0;
}

bool cli_device_is_raw(const cli_device_t *dev) {
    return dev ? dev->raw : false;
}

const char *cli_device_last_error(const cli_device_t *dev) {
    if (!dev || dev->last_error[0] == '\0') return NULL;
    return dev->last_error;
}

/* --------------------------------------------------------------- I/O image */

static int image_read(cli_device_t *dev, uint64_t offset, void *buf, uint32_t len) {
    if (len == 0) return 0;
    uint64_t absolute = dev->offset + offset;
#if defined(_WIN32)
    if (_fseeki64(dev->fp, (__int64)absolute, SEEK_SET) != 0) {
        set_error(dev, "seek image gagal");
        return -1;
    }
    size_t got = fread(buf, 1, len, dev->fp);
#else
    if (fseeko(dev->fp, (off_t)absolute, SEEK_SET) != 0) {
        set_error(dev, "seek image gagal");
        return -1;
    }
    size_t got = fread(buf, 1, len, dev->fp);
#endif
    if (got != len) {
        set_error(dev, "baca image pendek");
        return -1;
    }
    return 0;
}

static int image_write(cli_device_t *dev, uint64_t offset, const void *buf, uint32_t len) {
    if (!dev->writable) {
        set_error(dev, "image dibuka read-only");
        return -1;
    }
    if (len == 0) return 0;
    uint64_t absolute = dev->offset + offset;
#if defined(_WIN32)
    if (_fseeki64(dev->fp, (__int64)absolute, SEEK_SET) != 0) {
        set_error(dev, "seek image gagal");
        return -1;
    }
#else
    if (fseeko(dev->fp, (off_t)absolute, SEEK_SET) != 0) {
        set_error(dev, "seek image gagal");
        return -1;
    }
#endif
    if (fwrite(buf, 1, len, dev->fp) != len) {
        set_error(dev, "tulis image gagal");
        return -1;
    }
    return 0;
}

static int image_flush(cli_device_t *dev) {
    if (!dev->writable) return 0;
    if (fflush(dev->fp) != 0) {
        set_error(dev, "flush image gagal");
        return -1;
    }
#if defined(_WIN32)
    if (_commit(_fileno(dev->fp)) != 0) {
        set_error(dev, "commit image gagal");
        return -1;
    }
#else
    if (fsync(fileno(dev->fp)) != 0) {
        set_error(dev, "fsync image gagal");
        return -1;
    }
#endif
    return 0;
}

/* ----------------------------------------------------------- I/O device mentah */

#if defined(_WIN32)

static int raw_seek(cli_device_t *dev, uint64_t absolute) {
    LARGE_INTEGER pos;
    pos.QuadPart = (LONGLONG)absolute;
    if (!SetFilePointerEx(dev->handle, pos, NULL, FILE_BEGIN)) {
        set_error(dev, "seek device gagal");
        return -1;
    }
    return 0;
}

static int raw_read_aligned(cli_device_t *dev, uint64_t absolute, void *buf, uint32_t len) {
    if (raw_seek(dev, absolute) != 0) return -1;
    DWORD got = 0;
    if (!ReadFile(dev->handle, buf, (DWORD)len, &got, NULL) || got != len) {
        snprintf(dev->last_error, sizeof(dev->last_error),
                 "baca device gagal pada offset %llu (error %lu)",
                 (unsigned long long)absolute, (unsigned long)GetLastError());
        return -1;
    }
    return 0;
}

static int raw_write_aligned(cli_device_t *dev, uint64_t absolute, const void *buf, uint32_t len) {
    if (raw_seek(dev, absolute) != 0) return -1;
    DWORD put = 0;
    if (!WriteFile(dev->handle, buf, (DWORD)len, &put, NULL) || put != len) {
        DWORD code = GetLastError();
        snprintf(dev->last_error, sizeof(dev->last_error),
                 "tulis device gagal pada offset %llu: %s (error %lu)",
                 (unsigned long long)absolute, win_error_hint(code), (unsigned long)code);
        return -1;
    }
    return 0;
}

#endif /* _WIN32 */

static int raw_read(cli_device_t *dev, uint64_t offset, void *buf, uint32_t len) {
    if (len == 0) return 0;
    uint64_t absolute = dev->offset + offset;
    uint32_t sector = dev->sector ? dev->sector : 512;
    bool aligned = (absolute % sector) == 0 && (len % sector) == 0;

#if defined(_WIN32)
    if (aligned) return raw_read_aligned(dev, absolute, buf, len);

    uint64_t start = absolute - (absolute % sector);
    uint64_t end = absolute + len;
    if (end % sector) end += sector - (end % sector);
    if (end > dev->disk_size) end = dev->disk_size;
    if (end < start || (end - start) > 64U * 1024U * 1024U) {
        set_error(dev, "permintaan baca tidak sejajar terlalu besar");
        return -1;
    }
    uint32_t span = (uint32_t)(end - start);
    unsigned char *tmp = (unsigned char *)malloc(span ? span : 1);
    if (!tmp) {
        set_error(dev, "kehabisan memori untuk baca tidak sejajar");
        return -1;
    }
    if (raw_read_aligned(dev, start, tmp, span) != 0) {
        free(tmp);
        return -1;
    }
    memcpy(buf, tmp + (size_t)(absolute - start), len);
    free(tmp);
    return 0;
#else
    (void)aligned;
    size_t done = 0;
    while (done < len) {
        ssize_t got = pread(dev->fd, (unsigned char *)buf + done,
                            (size_t)(len - done), (off_t)(absolute + done));
        if (got < 0) {
            if (errno == EINTR) continue;
            set_error(dev, strerror(errno));
            return -1;
        }
        if (got == 0) {
            set_error(dev, "baca device pendek");
            return -1;
        }
        done += (size_t)got;
    }
    return 0;
#endif
}

static int raw_write(cli_device_t *dev, uint64_t offset, const void *buf, uint32_t len) {
    if (!dev->writable) {
        set_error(dev, "device dibuka read-only");
        return -1;
    }
    if (len == 0) return 0;
    uint64_t absolute = dev->offset + offset;
    uint32_t sector = dev->sector ? dev->sector : 512;

#if defined(_WIN32)
    bool aligned = (absolute % sector) == 0 && (len % sector) == 0;
    if (aligned) return raw_write_aligned(dev, absolute, buf, len);

    uint64_t start = absolute - (absolute % sector);
    uint64_t end = absolute + len;
    if (end % sector) end += sector - (end % sector);
    if (end > dev->disk_size) end = dev->disk_size;
    if (end < start || (end - start) > 64U * 1024U * 1024U) {
        set_error(dev, "permintaan tulis tidak sejajar terlalu besar");
        return -1;
    }
    uint32_t span = (uint32_t)(end - start);
    unsigned char *tmp = (unsigned char *)malloc(span ? span : 1);
    if (!tmp) {
        set_error(dev, "kehabisan memori untuk read-modify-write");
        return -1;
    }
    if (raw_read_aligned(dev, start, tmp, span) != 0) {
        free(tmp);
        return -1;
    }
    memcpy(tmp + (size_t)(absolute - start), buf, len);
    int rc = raw_write_aligned(dev, start, tmp, span);
    free(tmp);
    return rc;
#else
    (void)sector;
    size_t done = 0;
    while (done < len) {
        ssize_t put = pwrite(dev->fd, (const unsigned char *)buf + done,
                             (size_t)(len - done), (off_t)(absolute + done));
        if (put < 0) {
            if (errno == EINTR) continue;
            set_error(dev, strerror(errno));
            return -1;
        }
        if (put == 0) {
            set_error(dev, "tulis device pendek");
            return -1;
        }
        done += (size_t)put;
    }
    return 0;
#endif
}

/* --------------------------------------------------------------- API internal */

int cli_device_read_raw(cli_device_t *dev, uint64_t offset, void *buf, uint32_t len) {
    if (!dev || (!buf && len)) return -1;
    if (offset > dev->size || len > dev->size - offset) {
        set_error(dev, "baca di luar jangkauan device");
        return -1;
    }
    return dev->raw ? raw_read(dev, offset, buf, len)
                    : image_read(dev, offset, buf, len);
}

int cli_device_write_raw(cli_device_t *dev, uint64_t offset, const void *buf, uint32_t len) {
    if (!dev || (!buf && len)) return -1;
    if (offset > dev->size || len > dev->size - offset) {
        set_error(dev, "tulis di luar jangkauan device");
        return -1;
    }
    return dev->raw ? raw_write(dev, offset, buf, len)
                    : image_write(dev, offset, buf, len);
}

int cli_device_flush_raw(cli_device_t *dev) {
    if (!dev) return -1;
#if defined(_WIN32)
    if (dev->raw) {
        if (!FlushFileBuffers(dev->handle)) {
            set_error(dev, "flush device gagal");
            return -1;
        }
        return 0;
    }
    return image_flush(dev);
#else
    if (dev->raw) {
        if (fsync(dev->fd) != 0) {
            set_error(dev, strerror(errno));
            return -1;
        }
        return 0;
    }
    return image_flush(dev);
#endif
}

/* ------------------------------------------------------------- ext4 callback */

static int ext4_read_cb(ext4_blkdev_t *bdev, uint64_t offset, void *buf, uint32_t len) {
    cli_device_t *dev = (cli_device_t *)bdev->ctx;
    return cli_device_read_raw(dev, offset, buf, len) == 0 ? 0 : -1;
}

static int ext4_write_cb(ext4_blkdev_t *bdev, uint64_t offset, const void *buf, uint32_t len) {
    cli_device_t *dev = (cli_device_t *)bdev->ctx;
    return cli_device_write_raw(dev, offset, buf, len) == 0 ? 0 : -1;
}

static int ext4_flush_cb(ext4_blkdev_t *bdev) {
    cli_device_t *dev = (cli_device_t *)bdev->ctx;
    return cli_device_flush_raw(dev) == 0 ? 0 : -1;
}

static void fill_ext4_callbacks(cli_device_t *dev) {
    memset(&dev->ext4, 0, sizeof(dev->ext4));
    dev->ext4.ctx = dev;
    dev->ext4.read = ext4_read_cb;
    dev->ext4.write = dev->writable ? ext4_write_cb : NULL;
    dev->ext4.flush = ext4_flush_cb;
}
