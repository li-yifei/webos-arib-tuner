#include <errno.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <linux/dvb/dmx.h>
#include <linux/dvb/frontend.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

static int property(int fd, struct dtv_property *items, unsigned count, int write_property) {
    struct dtv_properties properties = {count, items};
    return ioctl(fd, write_property ? FE_SET_PROPERTY : FE_GET_PROPERTY, &properties);
}


enum { PID_COUNT = 8192, TS_SIZE = 188, FRAME_SIZE = 192, SECTION_SIZE = 1024 };
static volatile sig_atomic_t stopping;

struct section {
    size_t used;
    size_t length;
    int continuity;
    uint8_t data[SECTION_SIZE];
};

struct capture {
    const char *demux_path;
    int filters[PID_COUNT];
    struct section *sections[PID_COUNT];
};

static void stop(int signal_number) {
    (void)signal_number;
    stopping = 1;
}

static int filter_pid(struct capture *capture, unsigned pid, bool section) {
    if (pid >= PID_COUNT - 1) return 0;
    if (capture->filters[pid] < 0) {
        int fd = open(capture->demux_path, O_RDWR | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) return -1;
        struct dmx_pes_filter_params filter = {
            .pid = pid, .input = DMX_IN_FRONTEND, .output = DMX_OUT_TS_TAP,
            .pes_type = DMX_PES_OTHER, .flags = DMX_IMMEDIATE_START,
        };
        if (ioctl(fd, DMX_SET_PES_FILTER, &filter) < 0) {
            fprintf(stderr, "PID %#x: %s\n", pid, strerror(errno));
            close(fd);
            return -1;
        }
        capture->filters[pid] = fd;
    }
    if (section && !capture->sections[pid]) {
        capture->sections[pid] = calloc(1, sizeof(struct section));
        if (!capture->sections[pid]) return -1;
        capture->sections[pid]->continuity = -1;
    }
    return 0;
}

static unsigned read_pid(const uint8_t *p) {
    return ((p[0] & 0x1f) << 8) | p[1];
}

static unsigned descriptor_length(const uint8_t *p) {
    return ((p[0] & 0x0f) << 8) | p[1];
}

static int ca_descriptors(struct capture *capture, const uint8_t *p, size_t length) {
    while (length >= 2 && p[1] <= length - 2) {
        size_t size = p[1] + 2;
        if (p[0] == 0x09 && size >= 6 && filter_pid(capture, read_pid(p + 4), false) < 0)
            return -1;
        p += size;
        length -= size;
    }
    return 0;
}

static bool valid_crc(const uint8_t *data, size_t length) {
    uint32_t crc = 0xffffffff;
    while (length--) {
        crc ^= (uint32_t)*data++ << 24;
        for (unsigned bit = 0; bit < 8; bit++)
            crc = (crc << 1) ^ ((crc & 0x80000000) ? 0x04c11db7 : 0);
    }
    return crc == 0;
}

static int parse_section(struct capture *capture, const uint8_t *data, size_t length) {
    if (length < 12 || !(data[5] & 1) || !valid_crc(data, length)) return 0;
    size_t end = length - 4;
    if (data[0] == 0x00) { // PAT
        for (size_t i = 8; i + 4 <= end; i += 4) {
            bool program = data[i] || data[i + 1];
            if (filter_pid(capture, read_pid(data + i + 2), program) < 0) return -1;
        }
    } else if (data[0] == 0x01) { // CAT
        return ca_descriptors(capture, data + 8, end - 8);
    } else if (data[0] == 0x02 && end >= 12) { // PMT
        size_t info_length = descriptor_length(data + 10);
        if (info_length > end - 12) return 0;
        if (filter_pid(capture, read_pid(data + 8), false) < 0 ||
            ca_descriptors(capture, data + 12, info_length) < 0)
            return -1;
        for (size_t i = 12 + info_length; end - i >= 5;) {
            info_length = descriptor_length(data + i + 3);
            if (info_length > end - i - 5) break;
            if (filter_pid(capture, read_pid(data + i + 1), false) < 0 ||
                ca_descriptors(capture, data + i + 5, info_length) < 0)
                return -1;
            i += 5 + info_length;
        }
    }
    return 0;
}

static int section_bytes(struct capture *capture, struct section *state,
                         const uint8_t *bytes, size_t size, bool allow_new) {
    while (size && (state->used || allow_new)) {
        if (!state->used && *bytes == 0xff) break;
        size_t target = state->used < 3 ? 3 : state->length;
        size_t copy = target - state->used;
        if (copy > size) copy = size;
        memcpy(state->data + state->used, bytes, copy);
        state->used += copy;
        bytes += copy;
        size -= copy;

        if (state->used == 3) {
            state->length = 3 + descriptor_length(state->data + 1);
            if (state->length < 12 || state->length > sizeof(state->data)) {
                state->used = 0;
                break;
            }
        }
        if (state->used == state->length) {
            if (parse_section(capture, state->data, state->length) < 0) return -1;
            state->used = 0;
        }
    }
    return 0;
}

static int inspect_packet(struct capture *capture, const uint8_t *packet) {
    struct section *state = capture->sections[read_pid(packet + 1)];
    if (!state || !(packet[3] & 0x10)) return 0;
    size_t offset = (packet[3] & 0x20) ? 5 + packet[4] : 4;
    if (offset >= TS_SIZE || (packet[1] & 0x80)) {
        state->used = 0;
        return 0;
    }
    int continuity = packet[3] & 0x0f;
    if (state->continuity == continuity) return 0;
    if (((state->continuity + 1) & 0x0f) != continuity) state->used = 0;
    state->continuity = continuity;
    if (packet[1] & 0x40) {
        size_t pointer = packet[offset++];
        if (pointer > TS_SIZE - offset) {
            state->used = 0;
            return 0;
        }
        if (section_bytes(capture, state, packet + offset, pointer, false) < 0) return -1;
        offset += pointer;
        state->used = 0;
        return section_bytes(capture, state, packet + offset, TS_SIZE - offset, true);
    }
    return section_bytes(capture, state, packet + offset, TS_SIZE - offset, false);
}

static int read_stream(int dvr, struct capture *capture) {
    uint8_t raw[FRAME_SIZE * 512], ts[TS_SIZE * 512];
    size_t pending = 0;
    while (!stopping) {
        struct pollfd fds[] = {{dvr, POLLIN, 0}, {STDOUT_FILENO, 0, 0}};
        int ready = poll(fds, 2, 4000);
        if (ready < 0 && errno == EINTR) continue;
        if (fds[1].revents & (POLLERR | POLLHUP)) return 0;
        if (ready <= 0 || !(fds[0].revents & POLLIN)) {
            fprintf(stderr, "LG DVR stopped delivering packets\n");
            return -1;
        }
        ssize_t n = read(dvr, raw + pending, sizeof(raw) - pending);
        if (n < 0 && (errno == EAGAIN || errno == EINTR)) continue;
        if (n <= 0) { perror("read DVR"); return -1; }
        size_t available = pending + n, frames = available / FRAME_SIZE;
        for (size_t i = 0; i < frames; i++) {
            const uint8_t *packet = raw + i * FRAME_SIZE + 4;
            if (*packet != 0x47) {
                fprintf(stderr, "Invalid LG DVR frame sync\n");
                return -1;
            }
            if (inspect_packet(capture, packet) < 0) return -1;
            memcpy(ts + i * TS_SIZE, packet, TS_SIZE);
        }
        if (fwrite(ts, TS_SIZE, frames, stdout) != frames || fflush(stdout) == EOF) {
            if (errno == EPIPE || stopping) return 0;
            perror("write MPEG-TS");
            return -1;
        }
        pending = available % FRAME_SIZE;
        memmove(raw, raw + frames * FRAME_SIZE, pending);
    }
    return 0;
}

static bool number(const char *text, unsigned *result) {
    char *end;
    errno = 0;
    unsigned long value = strtoul(text, &end, 0);
    if (errno || end == text || *end || value > UINT32_MAX) return false;
    *result = value;
    return true;
}

int main(int argc, char **argv) {
    const char *program = argv[0];
    unsigned download = 1;
    if (argc > 1 && strcmp(argv[1], "--frontend") == 0) {
        if (argc < 4 || !number(argv[2], &download) || download > 2) {
            fprintf(stderr, "Expected --frontend 0, 1, or 2\n");
            return 2;
        }
        argc -= 2;
        argv += 2;
    }
    unsigned frequency, stream_id = UINT32_MAX;
    bool satellite = argc >= 2 && (strcmp(argv[1], "BS") == 0 || strcmp(argv[1], "CS") == 0);
    if ((!satellite && (argc != 3 || strcmp(argv[1], "GR") != 0)) ||
        (satellite && argc != 4) ||
        !number(argv[2], &frequency) || (satellite && !number(argv[3], &stream_id))) {
        fprintf(stderr, "Usage: %s [--frontend N] {GR FREQUENCY_HZ | (BS|CS) FREQUENCY_KHZ TSID}\n", program);
        return 2;
    }
    int system = satellite ? SYS_ISDBS : SYS_ISDBT;
    struct sigaction action = {.sa_handler = stop};
    sigemptyset(&action.sa_mask);
    sigaction(SIGTERM, &action, NULL);
    sigaction(SIGINT, &action, NULL);
    signal(SIGPIPE, SIG_IGN);

    char lock_path[64], frontend_path[64], demux_path[64], dvr_path[64];
    snprintf(lock_path, sizeof(lock_path), "/tmp/lg-isdb2k.frontend%u.lock", download);
    snprintf(frontend_path, sizeof(frontend_path), "/dev/dvb/adapter0/frontend%u", download);
    snprintf(demux_path, sizeof(demux_path), "/dev/dvb/adapter0/demux%u", download);
    snprintf(dvr_path, sizeof(dvr_path), "/dev/dvb/adapter0/dvr%u", download);
    int lock = open(lock_path, O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    if (lock < 0 || flock(lock, LOCK_EX | LOCK_NB) < 0) {
        perror("lock LG 2K frontend");
        return 1;
    }
    int frontend = open(frontend_path, O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (frontend < 0) { perror("open frontend"); return 1; }
    if (system == SYS_ISDBS)
        (void)ioctl(frontend, FE_SET_VOLTAGE, SEC_VOLTAGE_13);
    struct dtv_property tune[] = {
        {.cmd = DTV_CLEAR},
        {.cmd = DTV_DELIVERY_SYSTEM, .u.data = system},
        {.cmd = 94, .u.data = system},
        {.cmd = 103, .u.data = 0},
        {.cmd = DTV_FREQUENCY, .u.data = frequency},
        {.cmd = system == SYS_ISDBS ? 130 : DTV_BANDWIDTH_HZ,
            .u.data = system == SYS_ISDBS ? frequency : 6000000},
        {.cmd = system == SYS_ISDBS ? DTV_STREAM_ID : DTV_BANDWIDTH_HZ,
            .u.data = system == SYS_ISDBS ? stream_id : 6000000},
        {.cmd = 125, .u.data = frequency > 100000000 ? frequency / 1000 : frequency},
        {.cmd = 126, .u.data = 0},
        {.cmd = DTV_TUNE},
    };
    if (property(frontend, tune, sizeof(tune)/sizeof(*tune), 1) < 0) {
        perror("FE_SET_PROPERTY"); return 1;
    }
    fe_status_t status = 0;
    for (int n = 0; !stopping && n < 25; n++) {
        int rc = ioctl(frontend, FE_READ_STATUS, &status);
        if (rc == 0 && (status & FE_HAS_LOCK)) break;
        struct dtv_property vendor_status = {.cmd = 129};
        if (property(frontend, &vendor_status, 1, 0) == 0 && (vendor_status.u.data & FE_HAS_LOCK)) {
            status = vendor_status.u.data;
            break;
        }
        usleep(160000);
    }
    fprintf(stderr, "frequency=%u system=%d stream=0x%x status=0x%x\n", frequency, system, stream_id, status);
    if (!(status & FE_HAS_LOCK)) return 3;

    void *hal = dlopen("libhal_lg115x.so.2", RTLD_NOW | RTLD_LOCAL);
    if (!hal) { fprintf(stderr, "%s\n", dlerror()); return 10; }
    int (*initialize)(void) = dlsym(hal, "HAL_PVR_InitializeModule");
    int (*open_download)(unsigned) = dlsym(hal, "HAL_PVR_OpenDownloadDevice");
    int (*start_download)(unsigned) = dlsym(hal, "HAL_PVR_StartDownload");
    int (*stop_download)(unsigned) = dlsym(hal, "HAL_PVR_StopDownload");
    int (*close_download)(unsigned) = dlsym(hal, "HAL_PVR_CloseDownloadDevice");
    if (!initialize || !open_download || !start_download || !stop_download || !close_download)
        return 11;

    int result = 1, dvr = -1;
    bool started = false;
    struct capture *capture = calloc(1, sizeof(*capture));
    if (!capture) return 1;
    capture->demux_path = demux_path;
    for (unsigned pid = 0; pid < PID_COUNT; pid++) capture->filters[pid] = -1;

    if (initialize() != 0 || open_download(download) != 0) {
        fprintf(stderr, "Failed to open LG PVR download slot %u\n", download);
        goto free_capture;
    }

    // The HAL registers its own fd with the driver. The stream must use that fd.
    for (int i = 3; i < 128; i++) {
        char link[64], target[128];
        snprintf(link, sizeof(link), "/proc/self/fd/%d", i);
        ssize_t count = readlink(link, target, sizeof(target) - 1);
        if (count < 0) continue;
        target[count] = 0;
        if (strcmp(target, dvr_path) == 0) { dvr = i; break; }
    }
    if (dvr < 0) {
        fprintf(stderr, "LG PVR did not open %s\n", dvr_path);
        goto close_hal;
    }
    int flags = fcntl(dvr, F_GETFL);
    if (flags < 0 || fcntl(dvr, F_SETFL, flags | O_NONBLOCK) < 0) goto close_hal;

    // The external demodulators on ports 0 and 1 use parallel TS.
    static const unsigned ports[] = {0, 2, 1};
    uint32_t input[] = {1, ports[download], download == 1 ? 0 : 2};
    struct { uint32_t id; uint32_t size; uint64_t address; } route = {
        7, sizeof(input), (uintptr_t)input,
    };
    int route_fd = open(demux_path, O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (route_fd < 0) goto close_hal;
    int routed = ioctl(route_fd, 0x40106f35UL, &route);
    close(route_fd);
    if (routed < 0) { perror("LG demux set input"); goto close_hal; }

    const unsigned si_pids[] = {0, 1, 0x10, 0x11, 0x12, 0x14, 0x23, 0x24, 0x26, 0x27, 0x28, 0x29};
    for (size_t i = 0; i < sizeof(si_pids) / sizeof(*si_pids); i++) {
        if (filter_pid(capture, si_pids[i], i < 2) < 0) goto close_hal;
    }
    if (start_download(download) != 0) {
        fprintf(stderr, "Failed to start LG PVR download\n");
        goto close_hal;
    }
    started = true;
    result = read_stream(dvr, capture) == 0 ? 0 : 1;

close_hal:
    if (started) stop_download(download);
    for (unsigned pid = 0; pid < PID_COUNT; pid++) {
        if (capture->filters[pid] >= 0) close(capture->filters[pid]);
        free(capture->sections[pid]);
    }
    close_download(download);
free_capture:
    free(capture);
    dlclose(hal);
    close(frontend);
    close(lock);
    return result;
}
