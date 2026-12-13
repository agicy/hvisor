// SPDX-License-Identifier: GPL-2.0-only
/**
 * Copyright (c) 2025 Syswonder
 *
 * Syswonder Website:
 *      https://www.syswonder.org
 *
 * Authors:
 *      Guowei Li <2401213322@stu.pku.edu.cn>
 */
#define _GNU_SOURCE

#include "virtio_console.h"
#include "log.h"
#include "virtio.h"
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/time.h>
#include <termios.h>
#include <unistd.h>

static ConsoleDev *init_console_dev() {
    ConsoleDev *dev = calloc(1, sizeof(*dev));
    if (!dev)
        return NULL;
    if (pthread_mutex_init(&dev->rx_lock, NULL) != 0) {
        free(dev);
        return NULL;
    }
    if (pthread_mutex_init(&dev->tx_mtx, NULL) != 0) {
        pthread_mutex_destroy(&dev->rx_lock);
        free(dev);
        return NULL;
    }
    dev->tx_mtx_initialized = true;
    if (pthread_cond_init(&dev->tx_cond, NULL) != 0) {
        pthread_mutex_destroy(&dev->tx_mtx);
        pthread_mutex_destroy(&dev->rx_lock);
        free(dev);
        return NULL;
    }
    dev->tx_cond_initialized = true;
    dev->config.cols = 80;
    dev->config.rows = 25;
    dev->master_fd = -1;
    dev->slave_keepalive_fd = -1;
    dev->tx_kick_efd = -1;
    return dev;
}

static void virtio_console_event_handler(int fd, int epoll_type, void *param) {
    VirtIODevice *vdev = (VirtIODevice *)param;
    ConsoleDev *dev = (ConsoleDev *)vdev->dev;
    VirtQueue *vq = &vdev->vqs[CONSOLE_QUEUE_RX];
    if (fd != dev->master_fd ||
        !(epoll_type & (EPOLLIN | EPOLLERR | EPOLLHUP))) {
        log_error("Invalid console event");
        return;
    }
    if (dev->master_fd < 0 || vdev->type != VirtioTConsole) {
        log_error("console event handler should not be called");
        return;
    }
    pthread_mutex_lock(&dev->rx_lock);
    if (!dev->rx_ready) {
        pthread_mutex_unlock(&dev->rx_lock);
        return;
    }

    bool completed = false;
    // Bound one callback so queue stop can acquire rx_lock under load.
    for (unsigned int left = vq->num; left && !virtqueue_is_empty(vq); left--) {
        struct iovec *iov = NULL;
        uint16_t idx;
        int n = process_descriptor_chain(vq, &idx, &iov, NULL, 0, false);
        if (n < 1) {
            log_error("process_descriptor_chain failed");
            free(iov);
            dev->rx_ready = false;
            break;
        }
        ssize_t len;
        do {
            len = readv(fd, iov, n);
        } while (len < 0 && errno == EINTR);
        // A zero-capacity chain completes without consuming any PTY input.
        if (len == 0) {
            while (n > 0 && iov[n - 1].iov_len == 0)
                n--;
        }
        if (len < 0 || (len == 0 && n > 0)) {
            if (len == 0) {
                log_warn("Console PTY read returned no data");
                dev->rx_ready = false;
            } else if ((errno != EAGAIN && errno != EWOULDBLOCK) ||
                       (epoll_type & (EPOLLERR | EPOLLHUP))) {
                log_warn("Failed to read from console, errno is %d", errno);
                dev->rx_ready = false;
            }
            vq->last_avail_idx--;
            free(iov);
            break;
        }
        update_used_ring(vq, idx, len);
        completed = true;
        free(iov);
    }
    if (completed)
        virtio_inject_irq(vq);
    // Wait for another guest kick if the queue ran out of buffers or RX failed.
    if (dev->rx_ready && !virtqueue_is_empty(vq))
        dev->rx_ready = rearm_event(dev->event) == 0;
    pthread_mutex_unlock(&dev->rx_lock);
}

static void console_tx_wake(ConsoleDev *dev) {
    uint64_t one = 1;

    if (dev->tx_kick_efd < 0)
        return;
    do {
        if (write(dev->tx_kick_efd, &one, sizeof(one)) >= 0)
            break;
    } while (errno == EINTR);
}

static void console_tx_drain_wakeup(ConsoleDev *dev) {
    uint64_t val;

    if (dev->tx_kick_efd < 0)
        return;
    do {
        if (read(dev->tx_kick_efd, &val, sizeof(val)) >= 0)
            break;
    } while (errno == EINTR);
}

static void console_tx_end_reset(ConsoleDev *dev) {
    if (!dev || !dev->tx_mtx_initialized)
        return;
    pthread_mutex_lock(&dev->tx_mtx);
    if (dev->tx_reset) {
        dev->tx_reset = false;
        pthread_cond_broadcast(&dev->tx_cond);
    }
    pthread_mutex_unlock(&dev->tx_mtx);
}

/* Wait at a worker loop boundary while the device is being reset. */
static bool console_tx_worker_gate(ConsoleDev *dev) {
    bool closing;

    pthread_mutex_lock(&dev->tx_mtx);
    if (dev->tx_reset) {
        dev->tx_iov_count = 0;
        dev->tx_written = 0;
        dev->tx_paused = true;
        pthread_cond_broadcast(&dev->tx_cond);
        while (dev->tx_reset && !dev->tx_close)
            pthread_cond_wait(&dev->tx_cond, &dev->tx_mtx);
        dev->tx_paused = false;
    }
    closing = dev->tx_close;
    pthread_mutex_unlock(&dev->tx_mtx);
    return closing;
}

/* Account @len bytes accepted by the pty against the pending chain. */
static void console_tx_advance(ConsoleDev *dev, size_t len) {
    while (len > 0 && dev->tx_iov_pos < dev->tx_iov_count) {
        struct iovec *iov = &dev->tx_iov[dev->tx_iov_pos];

        if (len >= iov->iov_len) {
            len -= iov->iov_len;
            dev->tx_iov_pos++;
        } else {
            iov->iov_base = (uint8_t *)iov->iov_base + len;
            iov->iov_len -= len;
            len = 0;
        }
    }
}

enum console_tx_step {
    CONSOLE_TX_IDLE,
    CONSOLE_TX_PROGRESS,
    CONSOLE_TX_BLOCKED,
};

static enum console_tx_step console_tx_step(ConsoleDev *dev, VirtQueue *vq) {
    if (dev->tx_iov_count == 0) {
        struct VirtioBufConfig cfg = {
            .out_iov = dev->tx_iov,
            .max_out = VIRTQUEUE_CONSOLE_MAX_SIZE,
        };
        struct VirtioRequest req;
        uint16_t idx;
        int n;

        if (vq_is_empty(vq))
            return CONSOLE_TX_IDLE;

        idx = vq->avail_ring->ring[vq->last_avail_idx & (vq->num - 1)];
        n = process_descriptor_chain_buf(vq, idx, &cfg, &req);
        if (n < 1 || req.out_count == 0) {
            log_error("console tx: invalid descriptor chain at %u", idx);
            if (n < 1)
                vq->last_avail_idx++;
            update_used_ring(vq, idx, 0);
            return CONSOLE_TX_PROGRESS;
        }
        dev->tx_iov_count = req.out_count;
        dev->tx_iov_pos = 0;
        dev->tx_desc_idx = idx;
        dev->tx_written = 0;
    }

    while (dev->tx_iov_count > 0) {
        ssize_t len = writev(dev->master_fd,
                             &dev->tx_iov[dev->tx_iov_pos],
                             (int)(dev->tx_iov_count - dev->tx_iov_pos));

        if (len > 0) {
            dev->tx_written += (size_t)len;
            console_tx_advance(dev, (size_t)len);
            if (dev->tx_iov_pos == dev->tx_iov_count) {
                dev->tx_iov_count = 0;
                break;
            }
            continue;
        }
        if (len == 0) {
            dev->tx_iov_count = 0;
            break;
        }
        if (errno == EINTR)
            continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK)
            return CONSOLE_TX_BLOCKED;

        log_error("console tx: write to pty failed, errno=%d", errno);
        dev->tx_iov_count = 0;
        break;
    }

    update_used_ring(vq, dev->tx_desc_idx, (uint32_t)dev->tx_written);
    dev->tx_iov_count = 0;
    dev->tx_written = 0;
    return CONSOLE_TX_PROGRESS;
}

static bool console_tx_pump(ConsoleDev *dev, VirtQueue *vq, bool *blocked) {
    bool completed = false;

    *blocked = false;
    if (!vq->avail_ring || !vq->used_ring)
        return false;
    if (dev->tx_iov_count == 0 && vq_is_empty(vq))
        return false;

    for (;;) {
        enum console_tx_step step;

        virtqueue_disable_notify(vq);
        for (;;) {
            step = console_tx_step(dev, vq);
            if (step != CONSOLE_TX_PROGRESS) {
                *blocked = (step == CONSOLE_TX_BLOCKED);
                break;
            }
            completed = true;
        }
        virtqueue_enable_notify(vq);
        if (*blocked || vq_is_empty(vq))
            break;
    }
    return completed;
}

static void *console_tx_worker(void *arg) {
    VirtIODevice *vdev = (VirtIODevice *)arg;
    ConsoleDev *dev = vdev->dev;
    VirtQueue *vq = &vdev->vqs[CONSOLE_QUEUE_TX];

    while (!console_tx_worker_gate(dev)) {
        struct pollfd fds[2];
        bool blocked = false;
        int ret;

        if (console_tx_pump(dev, vq, &blocked))
            virtio_inject_irq(vq);

        fds[0].fd = dev->tx_kick_efd;
        fds[0].events = POLLIN;
        fds[0].revents = 0;
        fds[1].fd = blocked ? dev->master_fd : -1;
        fds[1].events = POLLOUT;
        fds[1].revents = 0;

        ret = poll(fds, 2, -1);
        if (ret < 0) {
            if (errno == EINTR)
                continue;
            log_error("console tx: poll failed, errno=%d", errno);
            continue;
        }
        if (fds[0].revents & POLLIN)
            console_tx_drain_wakeup(dev);
        if (fds[1].revents & (POLLERR | POLLHUP | POLLNVAL))
            log_error("console tx: pty master error, revents=%#x",
                      fds[1].revents);
    }
    return NULL;
}

static int virtio_console_init(VirtIODevice *vdev) {
    ConsoleDev *dev = (ConsoleDev *)vdev->dev;
    int master_fd, slave_fd;
    char *slave_name;
    struct termios term_io;

    master_fd = posix_openpt(O_RDWR | O_NOCTTY);
    if (master_fd < 0) {
        log_error("Failed to open master pty, errno is %d", errno);
        return -1;
    }
    if (grantpt(master_fd) < 0) {
        log_error("Failed to grant pty, errno is %d", errno);
        close(master_fd);
        return -1;
    }
    if (unlockpt(master_fd) < 0) {
        log_error("Failed to unlock pty, errno is %d", errno);
        close(master_fd);
        return -1;
    }
    slave_name = ptsname(master_fd);
    if (slave_name == NULL) {
        log_error("Failed to get slave name, errno is %d", errno);
        close(master_fd);
        return -1;
    }
    log_info("char device redirected to %s", slave_name);
    // Open and keep a slave fd in this process. Without a slave peer,
    // master poll/epoll keeps reporting EPOLLHUP and can cause busy loops.
    slave_fd = open(slave_name, O_RDWR);
    if (slave_fd < 0) {
        log_error("Failed to open slave pty, errno is %d", errno);
        close(master_fd);
        return -1;
    }

    // Disable line discipline to prevent the TTY
    // from echoing the characters sent from the master back to the master.
    dev->master_fd = master_fd;
    dev->slave_keepalive_fd = slave_fd;
    if (tcgetattr(slave_fd, &term_io) < 0) {
        log_error("Failed to read console PTY settings, errno is %d", errno);
        return -1;
    }
    cfmakeraw(&term_io);
    term_io.c_oflag |= ONLCR;
    if (tcsetattr(slave_fd, TCSAFLUSH, &term_io) < 0) {
        log_error("Failed to configure console PTY, errno is %d", errno);
        return -1;
    }

    if (set_nonblocking(dev->master_fd) < 0) {
        log_error("Failed to set nonblocking mode");
        return -1;
    }

    dev->event = add_event(dev->master_fd, EPOLLIN | EPOLLONESHOT,
                           virtio_console_event_handler, vdev);

    if (dev->event == NULL) {
        log_error("Can't register console event");
        return -1;
    }

    dev->tx_kick_efd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (dev->tx_kick_efd < 0) {
        log_error("console: failed to create TX eventfd, errno is %d", errno);
        return -1;
    }
    if (pthread_create(&dev->tx_tid, NULL, console_tx_worker, vdev) != 0) {
        log_error("console: failed to create the TX worker");
        close(dev->tx_kick_efd);
        dev->tx_kick_efd = -1;
        return -1;
    }
    dev->tx_thread_started = true;
    return 0;
}

static int virtio_console_rxq_notify_handler(VirtIODevice *vdev,
                                             VirtQueue *vq) {
    log_debug("%s", __func__);
    ConsoleDev *dev = (ConsoleDev *)vdev->dev;
    pthread_mutex_lock(&dev->rx_lock);
    int ret = 0;
    if (vq->ready && !virtqueue_is_empty(vq)) {
        ret = rearm_event(dev->event);
        dev->rx_ready = ret == 0;
    }
    pthread_mutex_unlock(&dev->rx_lock);
    return ret;
}

static int virtio_console_txq_notify_handler(VirtIODevice *vdev,
                                             VirtQueue *vq) {
    ConsoleDev *dev = (ConsoleDev *)vdev->dev;

    (void)vq;
    console_tx_end_reset(dev);
    console_tx_wake(dev);
    return 0;
}

static void virtio_console_set_queue_ready(VirtIODevice *vdev, VirtQueue *vq,
                                           uint8_t ready) {
    if (vq->vq_idx != CONSOLE_QUEUE_RX) {
        vq->ready = ready;
        return;
    }

    ConsoleDev *dev = vdev->dev;
    pthread_mutex_lock(&dev->rx_lock);
    vq->ready = ready;
    if (!ready)
        dev->rx_ready = false;
    pthread_mutex_unlock(&dev->rx_lock);
}

static void virtio_console_reset(VirtIODevice *vdev) {
    ConsoleDev *dev = vdev ? vdev->dev : NULL;

    virtio_console_set_queue_ready(vdev, &vdev->vqs[CONSOLE_QUEUE_RX], 0);
    if (!dev || !dev->tx_mtx_initialized)
        return;

    pthread_mutex_lock(&dev->tx_mtx);
    dev->tx_reset = true;
    pthread_mutex_unlock(&dev->tx_mtx);
    console_tx_wake(dev);

    pthread_mutex_lock(&dev->tx_mtx);
    while (dev->tx_thread_started && !dev->tx_paused && !dev->tx_close)
        pthread_cond_wait(&dev->tx_cond, &dev->tx_mtx);
    pthread_mutex_unlock(&dev->tx_mtx);
}

static void virtio_console_status_changed(VirtIODevice *vdev, uint32_t status) {
    ConsoleDev *dev = vdev ? vdev->dev : NULL;

    if (!dev || !(status & VIRTIO_CONFIG_S_DRIVER_OK))
        return;
    console_tx_end_reset(dev);
    console_tx_wake(dev);
}

static void virtio_console_close(VirtIODevice *vdev) {
    if (!vdev)
        return;

    ConsoleDev *dev = vdev->dev;
    if (dev) {
        /* Unregister before closing the fd so epoll cannot dispatch it. */
        if (dev->event) {
            remove_event(dev->event);
            free(dev->event);
            dev->event = NULL;
        }
        if (dev->tx_mtx_initialized) {
            pthread_mutex_lock(&dev->tx_mtx);
            dev->tx_close = true;
            if (dev->tx_cond_initialized)
                pthread_cond_broadcast(&dev->tx_cond);
            pthread_mutex_unlock(&dev->tx_mtx);
        }
        console_tx_wake(dev);
        if (dev->tx_thread_started)
            pthread_join(dev->tx_tid, NULL);
        if (dev->tx_kick_efd >= 0)
            close(dev->tx_kick_efd);
        if (dev->tx_cond_initialized)
            pthread_cond_destroy(&dev->tx_cond);
        if (dev->tx_mtx_initialized)
            pthread_mutex_destroy(&dev->tx_mtx);
        if (dev->master_fd >= 0)
            close(dev->master_fd);
        if (dev->slave_keepalive_fd >= 0)
            close(dev->slave_keepalive_fd);
        pthread_mutex_destroy(&dev->rx_lock);
        free(dev);
        vdev->dev = NULL;
    }
    free(vdev->vqs);
    vdev->vqs = NULL;
    free(vdev);
}

static int virtio_console_do_init(VirtIODevice *vdev,
                                  const VirtioDeviceParams *params) {
    (void)params;
    vdev->dev = init_console_dev();
    if (!vdev->dev)
        return -ENOMEM;
    return virtio_console_init(vdev);
}

const struct virtio_device_ops virtio_console_ops = {
    .type = VirtioTConsole,
    .features = CONSOLE_SUPPORTED_FEATURES,
    .num_queues = CONSOLE_MAX_QUEUES,
    .queue_max_size = VIRTQUEUE_CONSOLE_MAX_SIZE,
    .init = virtio_console_do_init,
    .close = virtio_console_close,
    .reset = virtio_console_reset,
    .status_changed = virtio_console_status_changed,
    .set_queue_ready = virtio_console_set_queue_ready,
    .notify_handlers =
        {
            [CONSOLE_QUEUE_RX] = virtio_console_rxq_notify_handler,
            [CONSOLE_QUEUE_TX] = virtio_console_txq_notify_handler,
        },
};

static int virtio_console_parse_params(const cJSON *json,
                                       VirtioDeviceParams *out) {
    (void)json;
    memset(out, 0, sizeof(*out));
    return 0;
}

static void virtio_console_free_params(VirtioDeviceParams *params) {
    (void)params;
}

const struct virtio_config_ops virtio_console_config_ops = {
    .parse = virtio_console_parse_params,
    .free = virtio_console_free_params,
};
