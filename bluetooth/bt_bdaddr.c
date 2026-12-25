/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "vendor.bt_bdaddr"

#include <errno.h>
#include <fcntl.h>
#include <log/log.h>
#include <poll.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define BTPROTO_HCI 1
#define HCI_CHANNEL_CONTROL 3
#define HCI_DEV_NONE 0xffff

#define MGMT_EV_CMD_COMPLETE 0x0001
#define MGMT_EV_CMD_STATUS 0x0002
#define MGMT_EV_INDEX_ADDED 0x0004
#define MGMT_EV_UNCONF_INDEX_ADDED 0x001d

#define MGMT_OP_READ_INDEX_LIST 0x0003
#define MGMT_OP_READ_UNCONF_INDEX_LIST 0x0036
#define MGMT_OP_SET_PUBLIC_ADDRESS 0x0039

#define BT_NV_PATH "/mnt/vendor/persist/bluetooth/.bt_nv.bin"
#define BT_NV_SIZE 9
#define BDADDR_LEN 6
#define MGMT_PKT_MAX 1024
#define HCI_WAIT_POLLS 60

struct sockaddr_hci {
    sa_family_t hci_family;
    unsigned short hci_dev;
    unsigned short hci_channel;
};

struct mgmt_pkt {
    uint16_t opcode;
    uint16_t index;
    uint16_t len;
    uint8_t data[MGMT_PKT_MAX];
} __attribute__((packed));

struct mgmt_ev_cmd_complete {
    uint16_t opcode;
    uint8_t status;
    uint8_t data[];
} __attribute__((packed));

struct mgmt_ev_cmd_status {
    uint16_t opcode;
    uint8_t status;
} __attribute__((packed));

struct mgmt_rp_index_list {
    uint16_t num_controllers;
    uint16_t index[];
} __attribute__((packed));

static bool bdaddr_is_valid(const uint8_t addr[BDADDR_LEN]) {
    bool all_zero = true;
    bool all_ff = true;

    for (size_t i = 0; i < BDADDR_LEN; i++) {
        if (addr[i] != 0x00) all_zero = false;
        if (addr[i] != 0xff) all_ff = false;
    }
    return !all_zero && !all_ff;
}

static void load_or_generate_bdaddr(uint8_t bdaddr[BDADDR_LEN]) {
    uint8_t nv[BT_NV_SIZE];
    int fd = open(BT_NV_PATH, O_RDONLY);
    if (fd >= 0) {
        ssize_t n = read(fd, nv, sizeof(nv));
        close(fd);
        if (n == BT_NV_SIZE && nv[0] == 0x01 && nv[1] == 0x01 && nv[2] == BDADDR_LEN &&
            bdaddr_is_valid(nv + 3)) {
            memcpy(bdaddr, nv + 3, BDADDR_LEN);
            return;
        }
        ALOGW("Invalid %s contents (read=%zd), falling back to random local BD_ADDR",
              BT_NV_PATH, n);
    } else {
        ALOGW("Failed to open %s: %s, falling back to random local BD_ADDR",
              BT_NV_PATH, strerror(errno));
    }

    int urfd = open("/dev/urandom", O_RDONLY);
    if (urfd >= 0) {
        ssize_t n = read(urfd, bdaddr, BDADDR_LEN);
        close(urfd);
        if (n != BDADDR_LEN) {
            memset(bdaddr, 0x22, BDADDR_LEN);
        }
    } else {
        memset(bdaddr, 0x22, BDADDR_LEN);
    }
    /* Enforce valid unicast locally-administered address on MSB byte */
    bdaddr[BDADDR_LEN - 1] = (bdaddr[BDADDR_LEN - 1] & 0xfe) | 0x02;
}

static int mgmt_send(int fd, uint16_t opcode, uint16_t index, const void* data, uint16_t len) {
    struct mgmt_pkt pkt = {
            .opcode = opcode,
            .index = index,
            .len = len,
    };

    if (len > sizeof(pkt.data)) return -EINVAL;
    if (len > 0 && data != NULL) memcpy(pkt.data, data, len);

    ssize_t total = (ssize_t)(6 + len);
    if (write(fd, &pkt, total) != total) {
        ALOGE("write(opcode=0x%04x) failed: %s", opcode, strerror(errno));
        return -errno;
    }
    return 0;
}

static ssize_t mgmt_recv(int fd, struct mgmt_pkt* ev, int timeout_ms) {
    struct pollfd pfd = {
            .fd = fd,
            .events = POLLIN,
    };
    int ret;

    do {
        ret = poll(&pfd, 1, timeout_ms);
    } while (ret < 0 && errno == EINTR);

    if (ret < 0) return -errno;
    if (ret == 0 || !(pfd.revents & POLLIN)) return -ETIMEDOUT;

    ssize_t n = read(fd, ev, sizeof(*ev));
    if (n < 6) return n < 0 ? -errno : -EIO;
    return n;
}

static bool index_list_contains(const struct mgmt_rp_index_list* rp, uint16_t payload_len,
                                uint16_t target) {
    if (payload_len < sizeof(*rp)) return false;
    size_t max_entries = (payload_len - sizeof(*rp)) / sizeof(uint16_t);
    size_t count = rp->num_controllers < max_entries ? rp->num_controllers : max_entries;

    for (size_t i = 0; i < count; i++) {
        if (rp->index[i] == target) return true;
    }
    return false;
}

int main(void) {
    uint8_t bdaddr[BDADDR_LEN];
    load_or_generate_bdaddr(bdaddr);

    int fd = socket(AF_BLUETOOTH, SOCK_RAW, BTPROTO_HCI);
    if (fd < 0) {
        ALOGE("socket(AF_BLUETOOTH) failed: %s", strerror(errno));
        return 1;
    }

    struct sockaddr_hci addr = {
            .hci_family = AF_BLUETOOTH,
            .hci_dev = HCI_DEV_NONE,
            .hci_channel = HCI_CHANNEL_CONTROL,
    };
    if (bind(fd, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
        ALOGE("bind(HCI_CHANNEL_CONTROL) failed: %s", strerror(errno));
        close(fd);
        return 1;
    }

    bool found_unconf = false;
    bool already_configured = false;

    for (int iter = 0; iter < HCI_WAIT_POLLS && !found_unconf && !already_configured; iter++) {
        struct mgmt_pkt ev = {};

        if (mgmt_send(fd, MGMT_OP_READ_INDEX_LIST, HCI_DEV_NONE, NULL, 0) < 0) break;
        while (mgmt_recv(fd, &ev, 500) > 0) {
            if (ev.opcode == MGMT_EV_INDEX_ADDED && ev.index == 0) {
                already_configured = true;
                break;
            }
            if (ev.opcode == MGMT_EV_UNCONF_INDEX_ADDED && ev.index == 0) {
                found_unconf = true;
                break;
            }
            if (ev.opcode == MGMT_EV_CMD_COMPLETE && ev.len >= sizeof(struct mgmt_ev_cmd_complete)) {
                const struct mgmt_ev_cmd_complete* cc =
                        (const struct mgmt_ev_cmd_complete*)ev.data;
                if (cc->opcode == MGMT_OP_READ_INDEX_LIST) {
                    const struct mgmt_rp_index_list* rp =
                            (const struct mgmt_rp_index_list*)cc->data;
                    uint16_t rplen = ev.len - sizeof(*cc);
                    if (cc->status == 0 && index_list_contains(rp, rplen, 0)) {
                        already_configured = true;
                    }
                    break;
                }
            }
        }
        if (already_configured || found_unconf) break;

        if (mgmt_send(fd, MGMT_OP_READ_UNCONF_INDEX_LIST, HCI_DEV_NONE, NULL, 0) < 0) break;
        while (mgmt_recv(fd, &ev, 500) > 0) {
            if (ev.opcode == MGMT_EV_INDEX_ADDED && ev.index == 0) {
                already_configured = true;
                break;
            }
            if (ev.opcode == MGMT_EV_UNCONF_INDEX_ADDED && ev.index == 0) {
                found_unconf = true;
                break;
            }
            if (ev.opcode == MGMT_EV_CMD_COMPLETE && ev.len >= sizeof(struct mgmt_ev_cmd_complete)) {
                const struct mgmt_ev_cmd_complete* cc =
                        (const struct mgmt_ev_cmd_complete*)ev.data;
                if (cc->opcode == MGMT_OP_READ_UNCONF_INDEX_LIST) {
                    const struct mgmt_rp_index_list* rp =
                            (const struct mgmt_rp_index_list*)cc->data;
                    uint16_t rplen = ev.len - sizeof(*cc);
                    if (cc->status == 0 && index_list_contains(rp, rplen, 0)) {
                        found_unconf = true;
                    }
                    break;
                }
            }
        }

        if (!found_unconf && !already_configured) {
            struct mgmt_pkt wait_ev = {};
            if (mgmt_recv(fd, &wait_ev, 500) > 0) {
                if (wait_ev.opcode == MGMT_EV_UNCONF_INDEX_ADDED && wait_ev.index == 0) {
                    found_unconf = true;
                } else if (wait_ev.opcode == MGMT_EV_INDEX_ADDED && wait_ev.index == 0) {
                    already_configured = true;
                }
            }
        }
    }

    if (already_configured) {
        ALOGI("hci0 is already configured");
        close(fd);
        return 0;
    }

    if (!found_unconf) {
        ALOGE("Timed out waiting for hci0 on MGMT control socket");
        close(fd);
        return 1;
    }

    if (mgmt_send(fd, MGMT_OP_SET_PUBLIC_ADDRESS, 0, bdaddr, BDADDR_LEN) < 0) {
        close(fd);
        return 1;
    }

    int rc = 1;
    for (int iter = 0; iter < 10; iter++) {
        struct mgmt_pkt ev = {};
        if (mgmt_recv(fd, &ev, 500) <= 0) continue;

        if (ev.opcode == MGMT_EV_CMD_COMPLETE && ev.len >= sizeof(struct mgmt_ev_cmd_complete)) {
            const struct mgmt_ev_cmd_complete* cc =
                    (const struct mgmt_ev_cmd_complete*)ev.data;
            if (cc->opcode == MGMT_OP_SET_PUBLIC_ADDRESS) {
                if (cc->status == 0) {
                    ALOGI("Configured hci0 public BD_ADDR (XX:XX:XX:XX:%02X:%02X)",
                          bdaddr[1], bdaddr[0]);
                    rc = 0;
                } else {
                    ALOGE("MGMT_OP_SET_PUBLIC_ADDRESS failed status=%u", cc->status);
                }
                break;
            }
        } else if (ev.opcode == MGMT_EV_CMD_STATUS && ev.len >= sizeof(struct mgmt_ev_cmd_status)) {
            const struct mgmt_ev_cmd_status* cs = (const struct mgmt_ev_cmd_status*)ev.data;
            if (cs->opcode == MGMT_OP_SET_PUBLIC_ADDRESS) {
                ALOGE("MGMT_OP_SET_PUBLIC_ADDRESS command status=%u", cs->status);
                break;
            }
        }
    }

    close(fd);
    return rc;
}
