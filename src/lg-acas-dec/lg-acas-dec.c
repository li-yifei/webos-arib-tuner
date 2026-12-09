#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <dlfcn.h>
#include <errno.h>
#include <signal.h>
#include <pthread.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/un.h>

#define IOCTL_SCI_SET 0x40106f00
#define MAX_BATCH     128
#define IO_BUF_SIZE   262144
#define SOCK_PATH     "/tmp/lg-acas-dec.sock"

typedef struct {
    uint32_t id;
    uint32_t size;
    uint64_t value;
} ext_control_t;

typedef struct {
    uint32_t tx_len;
    uint32_t rx_buf_size;
    uint64_t tx_buf;
    uint64_t rx_buf;
    uint64_t rx_len_ptr;
} sci_ext_apdu_t;

typedef struct {
    uint32_t key_parity;  // +0x00: 0=Even (sc=2), 1=Odd (sc=3)
    uint8_t  iv[16];      // +0x04
    uint32_t iv_len;      // +0x14
    uint8_t *payload;     // +0x18
    uint32_t payload_len; // +0x1c
} DescrambleInfo;

static int acas_fd = -1;
static uint8_t pcb_seq = 0;
static pthread_mutex_t acas_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t tee_mu = PTHREAD_MUTEX_INITIALIZER;

static int (*fn_init)(uint32_t);
static int (*fn_deinit)(uint32_t);
static int (*fn_read_sec)(void);
static int (*fn_get_param)(uint32_t, uint8_t*, uint32_t*);
static int (*fn_set_res)(uint32_t, uint8_t*, uint32_t);
static int (*fn_open)(uint32_t);
static int (*fn_close)(uint32_t);
static int (*fn_clear_key)(uint32_t);
static int (*fn_set_key)(uint32_t, uint8_t*, uint32_t, uint8_t*, uint32_t);
static int (*fn_desc_ext)(uint32_t, DescrambleInfo*, uint32_t);

static int sci_ioctl(uint32_t id, uint32_t size, uint64_t val) {
    ext_control_t c = { id, size, val };
    return ioctl(acas_fd, IOCTL_SCI_SET, &c);
}

static int acas_tx_locked(const uint8_t *apdu, uint32_t apdu_len, uint8_t *out, uint32_t *out_len) {
    uint8_t frame[300];
    frame[0] = 0x00;
    frame[1] = pcb_seq;
    frame[2] = (uint8_t)apdu_len;
    memcpy(frame + 3, apdu, apdu_len);
    uint8_t lrc = 0;
    for (uint32_t i = 0; i < apdu_len + 3; i++) lrc ^= frame[i];
    frame[apdu_len + 3] = lrc;
    pcb_seq ^= 0x40;

    uint32_t rx_len = 0;
    sci_ext_apdu_t req = {
        .tx_len = apdu_len + 4,
        .rx_buf_size = 512,
        .tx_buf = (uint64_t)(uintptr_t)frame,
        .rx_buf = (uint64_t)(uintptr_t)out,
        .rx_len_ptr = (uint64_t)(uintptr_t)&rx_len,
    };
    if (sci_ioctl(2, sizeof(req), (uint64_t)(uintptr_t)&req) < 0) return -1;
    *out_len = rx_len;
    return 0;
}

static int acas_tx(const uint8_t *apdu, uint32_t apdu_len, uint8_t *out, uint32_t *out_len) {
    pthread_mutex_lock(&acas_mu);
    int r = acas_tx_locked(apdu, apdu_len, out, out_len);
    if (r < 0) {
        r = acas_tx_locked(apdu, apdu_len, out, out_len);
    }
    pthread_mutex_unlock(&acas_mu);
    return r;
}

static int init_global_kcl(void) {
    pthread_mutex_lock(&acas_mu);
    sci_ioctl(0, 0, 0);
    sci_ioctl(1, 0, 0);
    pcb_seq = 0;
    uint8_t rx[512];
    uint32_t rx_len = 0;
    uint8_t cmd_int[] = {0x90, 0x30, 0x00, 0x01, 0x00};
    if (acas_tx_locked(cmd_int, sizeof(cmd_int), rx, &rx_len) < 0) {
        pthread_mutex_unlock(&acas_mu);
        fprintf(stderr, "[lg-acas-dec] INT failed\n");
        return -1;
    }

    pthread_mutex_lock(&tee_mu);
    fn_init(0);
    if (fn_clear_key) { fn_clear_key(0); fn_clear_key(1); }
    if (fn_close) { fn_close(0); fn_close(1); }
    if (fn_deinit) { fn_deinit(0); fn_deinit(1); }

    if (fn_init(0) != 0) {
        pthread_mutex_unlock(&tee_mu);
        pthread_mutex_unlock(&acas_mu);
        fprintf(stderr, "[lg-acas-dec] Initialize(0) failed\n");
        return -1;
    }
    fn_read_sec();

    uint8_t kcl_param[64];
    uint32_t kcl_param_len = sizeof(kcl_param);
    if (fn_get_param(0, kcl_param, &kcl_param_len) != 0) {
        pthread_mutex_unlock(&tee_mu);
        pthread_mutex_unlock(&acas_mu);
        fprintf(stderr, "[lg-acas-dec] GetScrambleKeyProtectCommandParam failed\n");
        return -1;
    }

    uint8_t cmd_kcl[80];
    cmd_kcl[0] = 0x90; cmd_kcl[1] = 0xA0; cmd_kcl[2] = 0x00; cmd_kcl[3] = 0x01;
    cmd_kcl[4] = (uint8_t)kcl_param_len;
    memcpy(cmd_kcl + 5, kcl_param, kcl_param_len);
    cmd_kcl[5 + kcl_param_len] = 0x00;
    if (acas_tx_locked(cmd_kcl, 6 + kcl_param_len, rx, &rx_len) < 0 || rx_len < 46) {
        pthread_mutex_unlock(&tee_mu);
        pthread_mutex_unlock(&acas_mu);
        fprintf(stderr, "[lg-acas-dec] KCL APDU failed (rx_len=%u)\n", rx_len);
        return -1;
    }
    if (fn_set_res(0, rx + 6, rx_len - 8) != 0) {
        pthread_mutex_unlock(&tee_mu);
        pthread_mutex_unlock(&acas_mu);
        fprintf(stderr, "[lg-acas-dec] SetScrambleKeyProtectCommandRes failed\n");
        return -1;
    }
    int r0 = fn_open(0);
    int r1 = fn_open(1);
    pthread_mutex_unlock(&tee_mu);
    pthread_mutex_unlock(&acas_mu);

    fprintf(stderr, "[lg-acas-dec] global KCL ready (open0=%d open1=%d)\n", r0, r1);
    return 0;
}

static inline uint16_t be16(const uint8_t *p) {
    return ((uint16_t)p[0] << 8) | p[1];
}

static int write_all(int fd, const uint8_t *buf, size_t n) {
    size_t off = 0;
    while (off < n) {
        ssize_t w = write(fd, buf + off, n - off);
        if (w < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        off += (size_t)w;
    }
    return 0;
}

static void *handle_client(void *arg) {
    int cfd = *(int *)arg;
    free(arg);

    uint8_t slot_byte = 0;
    if (read(cfd, &slot_byte, 1) != 1) {
        close(cfd);
        return NULL;
    }
    uint32_t acas_id = (uint32_t)slot_byte;
    if (acas_id > 1) acas_id = 0;

    fprintf(stderr, "[lg-acas-dec] client connected (slot=%u)\n", acas_id);

    uint8_t *buf = malloc(IO_BUF_SIZE);
    if (!buf) {
        close(cfd);
        return NULL;
    }
    size_t buf_len = 0;

    int key_set = 0;
    uint8_t last_ecm[256];
    uint32_t last_ecm_len = 0;
    uint8_t rx[512];
    uint32_t rx_len = 0;

    DescrambleInfo batch[MAX_BATCH];
    uint8_t *batch_sc_ptrs[MAX_BATCH];
    uint32_t batch_cnt = 0;

    for (;;) {
        ssize_t nr = read(cfd, buf + buf_len, IO_BUF_SIZE - buf_len);
        if (nr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (nr == 0) break;
        buf_len += (size_t)nr;

        size_t pos = 0;
        batch_cnt = 0;

        while (pos + 4 <= buf_len) {
            if (buf[pos] != 0x7f) {
                pos++;
                continue;
            }
            uint8_t tlv_type = buf[pos + 1];
            uint16_t tlv_len = be16(buf + pos + 2);
            if (pos + 4 + tlv_len > buf_len) break;

            uint8_t *tlv_pay = buf + pos + 4;
            uint8_t *mmtp = NULL;
            uint32_t mmtp_len = 0;
            if (tlv_type == 0x03 && tlv_len > 3) {
                uint8_t hdr_type = tlv_pay[2];
                uint32_t mmtp_off = 3;
                if (hdr_type == 0x20) mmtp_off = 3 + 18 + 4;       // Partial IPv4 (18B) + Partial UDP (4B)
                else if (hdr_type == 0x21) mmtp_off = 3;           // IPv4 no header
                else if (hdr_type == 0x60) mmtp_off = 3 + 38 + 4;  // Partial IPv6 (38B) + Partial UDP (4B)
                else if (hdr_type == 0x61) mmtp_off = 3;           // IPv6 no header
                if (mmtp_off + 12 <= tlv_len) {
                    mmtp = tlv_pay + mmtp_off;
                    mmtp_len = tlv_len - mmtp_off;
                }
            } else if (tlv_type == 0x02 && tlv_len > 48 + 12) {
                // Uncompressed IPv6 (40B) + UDP (8B)
                mmtp = tlv_pay + 48;
                mmtp_len = tlv_len - 48;
            } else if (tlv_type == 0x01 && tlv_len > 28 + 12) {
                // Uncompressed IPv4 (20B) + UDP (8B)
                mmtp = tlv_pay + 28;
                mmtp_len = tlv_len - 28;
            }

            if (mmtp != NULL) {
                {
                    uint8_t b0 = mmtp[0];
                    uint8_t b1 = mmtp[1];
                    int has_ext = (b0 >> 1) & 1;
                    int payload_type = b1 & 0x3f;
                    uint16_t pid = be16(mmtp + 2);

                    uint32_t off = (b0 & 0x20) ? 16 : 12;
                    int sc_ctrl = 0;
                    uint8_t *sc_byte_ptr = NULL;
                    if (has_ext && off + 4 <= mmtp_len) {
                        uint16_t ext_type = be16(mmtp + off);
                        uint16_t ext_len = be16(mmtp + off + 2);
                        if ((ext_type & 0x7fff) == 0x0000 && off + 4 + ext_len <= mmtp_len) {
                            uint32_t epos = off + 4;
                            uint32_t eend = off + 4 + ext_len;
                            while (epos + 4 <= eend) {
                                uint16_t st = be16(mmtp + epos) & 0x7fff;
                                uint16_t sl = be16(mmtp + epos + 2);
                                if (st == 0x0001 && epos + 4 + sl <= eend && sl >= 1) {
                                    sc_ctrl = (mmtp[epos + 4] >> 3) & 0x03;
                                    sc_byte_ptr = &mmtp[epos + 4];
                                }
                                epos += 4 + sl;
                            }
                        } else if ((ext_type & 0x7fff) == 0x0001 && ext_len >= 1) {
                            sc_ctrl = (mmtp[off + 4] >> 3) & 0x03;
                            sc_byte_ptr = &mmtp[off + 4];
                        }
                        off += 4 + ext_len;
                    }

                    if (payload_type == 2 && off + 14 < mmtp_len) {
                        uint8_t *sig = mmtp + off + 2;
                        uint32_t sig_len = mmtp_len - off - 2;
                        if (sig_len > 15 && sig[0] == 0x80 && sig[1] == 0x00) {
                            uint8_t *sec = sig + 5;
                            uint32_t sec_len = sig_len - 5;
                            if (sec_len > 12 && (sec[0] == 0x82 || sec[0] == 0x83)) {
                                uint16_t slen = ((sec[1] & 0x0f) << 8) | sec[2];
                                uint8_t *ecm_body = sec + 8;
                                uint32_t ecm_body_len = (slen > 9) ? (slen - 9) : 0;
                                if (8 + ecm_body_len <= sec_len && ecm_body_len > 26 && ecm_body_len <= 240 &&
                                    (ecm_body_len != last_ecm_len || memcmp(ecm_body, last_ecm, ecm_body_len) != 0)) {
                                    if (batch_cnt > 0) {
                                        pthread_mutex_lock(&tee_mu);
                                        int dr = fn_desc_ext(acas_id, batch, batch_cnt);
                                        pthread_mutex_unlock(&tee_mu);
                                        if (dr == 0) {
                                            for (uint32_t i = 0; i < batch_cnt; i++) {
                                                if (batch_sc_ptrs[i]) *batch_sc_ptrs[i] &= ~(0x03 << 3);
                                            }
                                        }
                                        batch_cnt = 0;
                                    }
                                    uint8_t cmd_ecm[260];
                                    cmd_ecm[0] = 0x90; cmd_ecm[1] = 0x34; cmd_ecm[2] = 0x00; cmd_ecm[3] = 0x01;
                                    cmd_ecm[4] = (uint8_t)ecm_body_len;
                                    memcpy(cmd_ecm + 5, ecm_body, ecm_body_len);
                                    cmd_ecm[5 + ecm_body_len] = 0x00;
                                    int txr = acas_tx(cmd_ecm, 6 + ecm_body_len, rx, &rx_len);
                                    if (txr != 0 || rx_len < 40 || rx[4] != 0x08 || rx[5] != 0x00) {
                                        // Auto-recover if ACAS chip lost KCL (e.g. ret=a202)
                                        fprintf(stderr, "[lg-acas-dec] slot=%u ECM txr=%d rx_len=%u ret=%02x%02x, re-init KCL\n",
                                                acas_id, txr, rx_len, rx_len > 4 ? rx[4] : 0, rx_len > 5 ? rx[5] : 0);
                                        if (init_global_kcl() == 0) {
                                            txr = acas_tx(cmd_ecm, 6 + ecm_body_len, rx, &rx_len);
                                        }
                                    }
                                    if (txr == 0 && rx_len >= 40 && rx[4] == 0x08 && rx[5] == 0x00) {
                                        pthread_mutex_lock(&tee_mu);
                                        int kr = fn_set_key(acas_id, rx + 6, 32, ecm_body, ecm_body_len);
                                        pthread_mutex_unlock(&tee_mu);
                                        if (kr != 0) {
                                            fprintf(stderr, "[lg-acas-dec] slot=%u SetDescrambleKey err=%d, re-init KCL\n", acas_id, kr);
                                            if (init_global_kcl() == 0) {
                                                txr = acas_tx(cmd_ecm, 6 + ecm_body_len, rx, &rx_len);
                                                if (txr == 0 && rx_len >= 40 && rx[4] == 0x08 && rx[5] == 0x00) {
                                                    pthread_mutex_lock(&tee_mu);
                                                    kr = fn_set_key(acas_id, rx + 6, 32, ecm_body, ecm_body_len);
                                                    pthread_mutex_unlock(&tee_mu);
                                                }
                                            }
                                        }
                                        if (kr == 0) {
                                            if (!key_set) {
                                                fprintf(stderr, "[lg-acas-dec] key set (slot=%u, pid=0x%04x, ecm=%uB)\n",
                                                        acas_id, pid, ecm_body_len);
                                            }
                                            key_set = 1;
                                            memcpy(last_ecm, ecm_body, ecm_body_len);
                                            last_ecm_len = ecm_body_len;
                                        }
                                    }
                                }
                            }
                        }
                    } else if (payload_type == 0 && (sc_ctrl == 2 || sc_ctrl == 3) && key_set && off + 8 < mmtp_len) {
                        uint32_t pay_len = mmtp_len - off - 8;
                        if (pay_len > 0 && pay_len <= 2048) {
                            DescrambleInfo *di = &batch[batch_cnt];
                            memset(di, 0, sizeof(*di));
                            di->key_parity = (sc_ctrl == 3) ? 1 : 0;
                            di->iv[0] = mmtp[2];
                            di->iv[1] = mmtp[3];
                            di->iv[2] = mmtp[8];
                            di->iv[3] = mmtp[9];
                            di->iv[4] = mmtp[10];
                            di->iv[5] = mmtp[11];
                            di->iv_len = 16;
                            di->payload = mmtp + off + 8;
                            di->payload_len = pay_len;
                            batch_sc_ptrs[batch_cnt] = sc_byte_ptr;
                            batch_cnt++;

                            if (batch_cnt == MAX_BATCH) {
                                pthread_mutex_lock(&tee_mu);
                                int dr = fn_desc_ext(acas_id, batch, batch_cnt);
                                pthread_mutex_unlock(&tee_mu);
                                if (dr == 0) {
                                    for (uint32_t i = 0; i < batch_cnt; i++) {
                                        if (batch_sc_ptrs[i]) *batch_sc_ptrs[i] &= ~(0x03 << 3);
                                    }
                                }
                                batch_cnt = 0;
                            }
                        }
                    }
                }
            }
            pos += 4 + tlv_len;
        }

        if (batch_cnt > 0) {
            pthread_mutex_lock(&tee_mu);
            int dr = fn_desc_ext(acas_id, batch, batch_cnt);
            pthread_mutex_unlock(&tee_mu);
            if (dr == 0) {
                for (uint32_t i = 0; i < batch_cnt; i++) {
                    if (batch_sc_ptrs[i]) *batch_sc_ptrs[i] &= ~(0x03 << 3);
                }
            }
            batch_cnt = 0;
        }

        if (pos > 0) {
            if (write_all(cfd, buf, pos) < 0) break;
            if (pos < buf_len) {
                memmove(buf, buf + pos, buf_len - pos);
            }
            buf_len -= pos;
        }
    }

    if (fn_clear_key) {
        pthread_mutex_lock(&tee_mu);
        fn_clear_key(acas_id);
        pthread_mutex_unlock(&tee_mu);
    }
    free(buf);
    close(cfd);
    fprintf(stderr, "[lg-acas-dec] client closed (slot=%u)\n", acas_id);
    return NULL;
}

int main(int argc, char **argv) {
    const char *sock_path = (argc > 1) ? argv[1] : SOCK_PATH;
    signal(SIGPIPE, SIG_IGN);

    const char *hal_candidates[] = {
        "libhal_lg115x.so.2",
        "libhal_lg115x.so.0",
        "libhal_lg115x.so",
        NULL
    };
    void *h = NULL;
    for (int i = 0; hal_candidates[i] != NULL; i++) {
        h = dlopen(hal_candidates[i], RTLD_NOW | RTLD_GLOBAL);
        if (h) {
            fprintf(stderr, "[lg-acas-dec] loaded %s\n", hal_candidates[i]);
            break;
        }
    }
    if (!h) {
        fprintf(stderr, "[lg-acas-dec] dlopen libhal_lg115x failed: %s\n", dlerror());
        return 1;
    }

    fn_init = dlsym(h, "HAL_ACAS_LIB_Initialize");
    fn_deinit = dlsym(h, "HAL_ACAS_LIB_DeInitialize");
    fn_read_sec = dlsym(h, "HAL_ACAS_LIB_ReadSecureData");
    fn_get_param = dlsym(h, "HAL_ACAS_LIB_GetScrambleKeyProtectCommandParam");
    fn_set_res = dlsym(h, "HAL_ACAS_LIB_SetScrambleKeyProtectCommandRes");
    fn_open = dlsym(h, "HAL_ACAS_LIB_Open");
    fn_close = dlsym(h, "HAL_ACAS_LIB_Close");
    fn_clear_key = dlsym(h, "HAL_ACAS_LIB_ClearDescrambleKey");
    fn_set_key = dlsym(h, "HAL_ACAS_LIB_SetDescrambleKey");
    fn_desc_ext = dlsym(h, "HAL_ACAS_LIB_Descramble_ext");

    if (!fn_init || !fn_read_sec || !fn_get_param || !fn_set_res || !fn_open || !fn_set_key || !fn_desc_ext) {
        fprintf(stderr, "[lg-acas-dec] missing HAL_ACAS_LIB symbols\n");
        return 1;
    }

    acas_fd = open("/dev/dvb/adapter0/acas0", O_RDWR);
    if (acas_fd < 0) {
        perror("[lg-acas-dec] open acas0");
        return 1;
    }

    if (init_global_kcl() != 0) return 1;

    unlink(sock_path);
    int sfd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (sfd < 0) { perror("socket"); return 1; }

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, sock_path, sizeof(addr.sun_path) - 1);
    if (bind(sfd, (struct sockaddr *)&addr, sizeof(addr)) < 0) { perror("bind"); return 1; }
    if (listen(sfd, 8) < 0) { perror("listen"); return 1; }

    fprintf(stderr, "[lg-acas-dec] daemon listening on %s\n", sock_path);

    for (;;) {
        int cfd = accept(sfd, NULL, NULL);
        if (cfd < 0) {
            if (errno == EINTR) continue;
            break;
        }
        int *pfd = malloc(sizeof(int));
        *pfd = cfd;
        pthread_t th;
        if (pthread_create(&th, NULL, handle_client, pfd) == 0) {
            pthread_detach(th);
        } else {
            close(cfd);
            free(pfd);
        }
    }

    close(sfd);
    unlink(sock_path);
    close(acas_fd);
    return 0;
}
