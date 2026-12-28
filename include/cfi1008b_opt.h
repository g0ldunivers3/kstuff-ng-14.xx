#ifndef CFI1008B_OPT_H
#define CFI1008B_OPT_H

#include <stdint.h>
#include <stdbool.h>

typedef struct cfi_notify_req {
    int type;
    int req_id;
    int priority;
    int msg_id;
    int target_id_type;
    int target_id;
    int user_id;
    int unk3;
    int unk4;
    int unk5;
    int unk6;
    int unk7;
    char message[1024];
} cfi_notify_req_t;

int cfi1008b_is_l1_pressed(void);
void cfi1008b_send_notification(const char *message);
void cfi1008b_run_watchdog(void);
void cfi1008b_apply_network_sysctls(void);
void cfi1008b_quick_check_homebrew(const char *dir_path);
int cfi1008b_start_qos_monitor(void);

#endif /* CFI1008B_OPT_H */
