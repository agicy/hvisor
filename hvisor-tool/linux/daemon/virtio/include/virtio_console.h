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
#ifndef _HVISOR_VIRTIO_CONSOLE_H
#define _HVISOR_VIRTIO_CONSOLE_H
#include "event_monitor.h"
#include "virtio.h"
#include <linux/virtio_console.h>

#define CONSOLE_SUPPORTED_FEATURES                                             \
    ((1ULL << VIRTIO_F_VERSION_1) | (1ULL << VIRTIO_CONSOLE_F_SIZE))
#define CONSOLE_MAX_QUEUES 2
#define VIRTQUEUE_CONSOLE_MAX_SIZE 64
#define CONSOLE_QUEUE_RX 0
#define CONSOLE_QUEUE_TX 1

typedef struct virtio_console_config ConsoleConfig;
typedef struct virtio_console_dev {
    ConsoleConfig config;
    int master_fd;
    int slave_keepalive_fd;
    pthread_mutex_t rx_lock;
    bool rx_ready;
    struct hvisor_event *event;

    /*
     * TX queue worker (guest -> pty).  The upstream console handler used to
     * complete a TX descriptor even when nonblocking writev() returned
     * EAGAIN or only part of the chain; that loses guest output under pty
     * backpressure.  Keep the pending chain and wait for POLLOUT instead.
     */
    int tx_kick_efd;
    pthread_t tx_tid;
    bool tx_thread_started;
    bool tx_paused;
    struct iovec tx_iov[VIRTQUEUE_CONSOLE_MAX_SIZE];
    unsigned int tx_iov_count;
    unsigned int tx_iov_pos;
    uint16_t tx_desc_idx;
    size_t tx_written;

    pthread_mutex_t tx_mtx;
    pthread_cond_t tx_cond;
    bool tx_mtx_initialized;
    bool tx_cond_initialized;
    bool tx_reset;
    bool tx_close;
} ConsoleDev;

extern const struct virtio_device_ops virtio_console_ops;
extern const struct virtio_config_ops virtio_console_config_ops;

#endif
