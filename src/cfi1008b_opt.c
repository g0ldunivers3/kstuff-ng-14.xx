#define _GNU_SOURCE
#include <sys/param.h>
#include <sys/types.h>
#include <sys/user.h>
#include <sys/sysctl.h>
#include <sys/stat.h>
#include <sys/ioctl.h>
#include <sys/rtprio.h>
#include <sys/resource.h>
#include <sys/cpuset.h>
#include <fcntl.h>
#include <unistd.h>
#include <pthread.h>
#include <pthread_np.h>
#include <dirent.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include "cfi1008b_opt.h"

extern int sceKernelSendNotificationRequest(int device, const cfi_notify_req_t *req, size_t size, int flags);

#define REGION_LIMIT 1
#define SCE_PAD_BUTTON_L1 0x00000400
#define ICC_FAN_SET_TARGET_TEMP _IOW('F', 1, uint8_t)
#define CFI1008B_TARGET_TEMP_C  65

typedef struct ScePadData {
    uint32_t buttons;
    uint8_t lx;
    uint8_t ly;
    uint8_t rx;
    uint8_t ry;
    uint8_t padding[48];
} ScePadData;

extern int scePadInit(void);
extern int scePadOpen(int userID, int type, int index, const void *param);
extern int scePadClose(int handle);
extern int scePadReadState(int handle, ScePadData *data);

static volatile bool g_qos_running = false;
static pthread_t g_qos_thread;

static void safe_sysctl_set_int(const char *name, int val) {
    int old_val = 0;
    size_t len = sizeof(old_val);
    sysctlbyname(name, &old_val, &len, &val, sizeof(val));
}

static void cfi1008b_apply_fan_target(uint8_t temp_c) {
    int fd = open("/dev/icc_fan", O_RDWR);
    if (fd >= 0) {
        ioctl(fd, ICC_FAN_SET_TARGET_TEMP, &temp_c);
        close(fd);
    }
}

int cfi1008b_is_l1_pressed(void) {
    int is_pressed = 0;
    if (scePadInit() < 0) return 0;

    int handle = scePadOpen(0xFF, 0, 0, NULL);
    if (handle > 0) {
        ScePadData pad_data;
        memset(&pad_data, 0, sizeof(pad_data));
        if (scePadReadState(handle, &pad_data) >= 0) {
            if (pad_data.buttons & SCE_PAD_BUTTON_L1) {
                is_pressed = 1;
            }
        }
        scePadClose(handle);
    }
    return is_pressed;
}

void cfi1008b_send_notification(const char *message) {
    if (!message) return;
    cfi_notify_req_t req;
    memset(&req, 0, sizeof(req));
    req.type = 0;
    req.priority = 1;
    req.target_id_type = 0;
    req.target_id = -1;
    req.user_id = -1;
    strncpy(req.message, message, sizeof(req.message) - 1);
    req.message[sizeof(req.message) - 1] = '\0';
    sceKernelSendNotificationRequest(0, &req, sizeof(req), 0);
}

void cfi1008b_run_watchdog(void) {
    const char *dirty_flag = "/data/.dirty_shutdown";
    struct stat st;
    if (stat(dirty_flag, &st) == 0) {
        unlink("/data/temp_cache.bin");
        unlink(dirty_flag);
    }
    int fd = open(dirty_flag, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd >= 0) {
        ssize_t wr = write(fd, "1", 1);
        (void)wr;
        close(fd);
    }
}

void cfi1008b_apply_network_sysctls(void) {
    safe_sysctl_set_int("kern.ipc.maxsockbuf", 16777216);
    safe_sysctl_set_int("net.inet.tcp.recvspace", 4194304);
    safe_sysctl_set_int("net.inet.tcp.sendspace", 4194304);
    safe_sysctl_set_int("kern.ipc.somaxconn", 2048);
    safe_sysctl_set_int("net.inet.tcp.rfc1323", 1);
    safe_sysctl_set_int("kern.maxfiles", 65536);
    safe_sysctl_set_int("kern.maxfilesperproc", 32768);
    safe_sysctl_set_int("kern.coredump", 0);
}

void cfi1008b_quick_check_homebrew(const char *dir_path) {
    if (!dir_path) return;
    DIR *dir = opendir(dir_path);
    if (!dir) return;

    struct dirent *entry;
    char path[1024];
    char eboot[1050];

    while ((entry = readdir(dir)) != NULL) {
        if (entry->d_name[0] == '.') continue;
        snprintf(path, sizeof(path), "%s/%s", dir_path, entry->d_name);
        chmod(path, 0777);

        snprintf(eboot, sizeof(eboot), "%s/eboot.bin", path);
        struct stat st;
        if (stat(eboot, &st) == 0 && st.st_size > 0x100) {
            int fd = open(eboot, O_RDONLY);
            if (fd >= 0) {
                uint32_t magic = 0;
                if (read(fd, &magic, sizeof(magic)) == sizeof(magic)) {
                    if (magic == 0x464C457F || magic == 0x1D534345) {
                        chmod(eboot, 0777);
                    } else {
                        chmod(eboot, 0666);
                    }
                }
                close(fd);
            }
        }
    }
    closedir(dir);
}

static void *cfi1008b_qos_thread_func(void *arg) {
    (void)arg;
    struct rtprio rtp_idle = { .type = RTP_PRIO_IDLE, .prio = RTP_PRIO_MAX };
    struct rtprio rtp_norm = { .type = RTP_PRIO_NORMAL, .prio = 0 };

    while (g_qos_running) {
        cfi1008b_apply_fan_target(CFI1008B_TARGET_TEMP_C);

        int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_ALL, 0 };
        size_t len = 0;

        if (sysctl(mib, 3, NULL, &len, NULL, 0) == 0 && len > 0) {
            struct kinfo_proc *procs = (struct kinfo_proc *)malloc(len);
            if (procs) {
                if (sysctl(mib, 3, procs, &len, NULL, 0) == 0) {
                    size_t count = len / sizeof(struct kinfo_proc);
                    int game_pid = -1;

                    for (size_t i = 0; i < count; i++) {
                        if (strncmp(procs[i].ki_comm, "PPSA", 4) == 0) {
                            game_pid = procs[i].ki_pid;
                            break;
                        }
                    }

                    for (size_t i = 0; i < count; i++) {
                        const char *pname = procs[i].ki_comm;
                        pid_t pid = procs[i].ki_pid;
                        if (strstr(pname, "transmission") || strstr(pname, "ftpsrv") ||
                            strstr(pname, "websrv") || strstr(pname, "SceVideoCore")) {
                            if (game_pid > 0) {
                                setpriority(PRIO_PROCESS, pid, 19);
                                rtprio(RTP_SET, pid, &rtp_idle);
                            } else {
                                rtprio(RTP_SET, pid, &rtp_norm);
                                setpriority(PRIO_PROCESS, pid, 0);
                            }
                        }
                    }
                }
                free(procs);
            }
        }
        sleep(2);
    }
    return NULL;
}

int cfi1008b_start_qos_monitor(void) {
    if (g_qos_running) return 0;
    g_qos_running = true;

    pthread_attr_t attr;
    pthread_attr_init(&attr);

    cpuset_t cpuset;
    CPU_ZERO(&cpuset);
    CPU_SET(6, &cpuset);
    CPU_SET(7, &cpuset);
    pthread_attr_setaffinity_np(&attr, sizeof(cpuset_t), &cpuset);

    if (pthread_create(&g_qos_thread, &attr, cfi1008b_qos_thread_func, NULL) != 0) {
        g_qos_running = false;
        pthread_attr_destroy(&attr);
        return -1;
    }
    pthread_attr_destroy(&attr);
    return 0;
}
