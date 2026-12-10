/* An output's receiver thread: finding its stream and showing it. */
#include "receiver.h"
#include "audio_out.h"
#include "audio_play.h"
#include "codec_probe.h"
#include "device.h"
#include "frame.h"
#include "hwdec.h"
#include "hwdec_stream.h"
#include "local_input.h"
#include "output.h"
#include "pacing.h"
#include "rtp.h"
#include "rtp_net.h"
#include "share.h"
#include "source_switch.h"
#include "srt.h"
#include "srt_offer.h"
#include "status.h"

void *receiver(void *arg)
{
    struct output *o = arg;
    if (o->disabled) {
        status_set(o, "disabled", "", "", "");
        return NULL;
    }
    const char *bw_s = ocfg(o->n, "BANDWIDTH", cfg("PINDI_BANDWIDTH", "highest"));
    NDIlib_recv_bandwidth_e bandwidth =
        !strcasecmp(bw_s, "lowest") ? NDIlib_recv_bandwidth_lowest : NDIlib_recv_bandwidth_highest;
    /* Many senders (screen capture, static graphics) only send frames on change. */
    int frame_timeout = atoi(cfg("PINDI_FRAME_TIMEOUT_MS", "0"));
    int stats_ms = atoi(cfg("PINDI_STATS_SEC", "60")) * 1000;
    /* A fixed source IP is also given to discovery directly, so it works across subnets. */
    char extra_ips[512];
    const char *extra = cfg("PINDI_EXTRA_IPS", "");
    snprintf(extra_ips, sizeof extra_ips, "%s%s%s", extra, *o->source_ip && *extra ? "," : "", o->source_ip);
    uint64_t switch_seen = 0;
    uint64_t switch_check = 0;
    char recv_name[128];
    snprintf(recv_name, sizeof recv_name, nout > 1 ? "PiNDI %s output %d" : "PiNDI %s", serial, o->n);
    /* The plane decides the pixel format: YUV straight through if it can, else RGB from the SDK. */
    NDIlib_recv_color_format_e color = (o->has_uyvy || o->has_nv16) ? NDIlib_recv_color_format_UYVY_BGRA
                                                                      : NDIlib_recv_color_format_BGRX_BGRA;
    bool audio_on = strcasecmp(o->audio_s, "off") != 0;
    audio_info(o, audio_on ? "" : "off");
    const char *tr_s = ocfg(o->n, "VIA", cfg("PINDI_VIA", "auto"));
    int transport = o->low_delay ? TR_NDI /* SRT's resend buffer and H.264 cost frames */
                    : !strcasecmp(tr_s, "ndi") ? TR_NDI : !strcasecmp(tr_s, "srt") ? TR_SRT : TR_AUTO;
    /* SRT where the sender offers it: always when asked for, else with the hardware decoder (NDI's SpeedHQ is
     * the better picture where both are decoded in software). */
    bool offer_ok = transport == TR_SRT || (transport == TR_AUTO && *hw_dev && o->has_nv12);
    char offer_src[256] = "", offer_url[96] = "";
    uint64_t offer_retry_at = 0, offer_said = 0;
    bool offer_warned = false;
    int offer_fails = 0; /* in a row: each doubles the wait before the next try (auto: 1 min to 16 min) */
    struct offer_probe probe = { .on = false };

    NDIlib_find_instance_t find = NULL;
    NDIlib_recv_instance_t recv = NULL;
    uint64_t find_created = 0, last_match = 0, recv_start = 0, last_alive = 0, last_frame = 0;
    bool find_no_ip = false; /* the finder was made while the device had no IPv4 address */
    uint64_t ip_check = 0;
    uint64_t last_stats = 0, last_sources = 0;
    uint32_t last_count = UINT32_MAX;
    char cur_src[256] = "", cur_url[128] = "", failed_src[256] = "", last_src[256] = "";
    /* The address stream left_src was last found to have moved away from (for 2 min). */
    char left_url[128] = "", left_src[256] = "";
    uint64_t left_at = 0;
    bool got_frame = false, on_backup = false;
    uint64_t search_since = 0, primary_check = 0, splash_at = 0;
    /* NDI|HX H.264 through the hardware decoder (see hwdec_*): the receiver then gets compressed frames. */
    struct hwdec hw = { .fd = -1 };
    bool hx_mode = false;
    char hw_failed[256] = ""; /* the source the hardware decoder failed on: the NDI library decodes it */
    int last_w = 0, last_h = 0;
    uint64_t key_asked = 0;
    int prev_conns = -1; /* connections to the sender at the last check; -1: none yet */
    bool recheck = false; /* the sender reconnected: check its codec once the last check is a minute old */
    uint64_t drop_check = 0;  /* when the dropped-frame count was last looked at (0: not yet) */
    int64_t drops_seen = 0;   /* the receiver's dropped video frames then */
    bool following = false; /* showing another output's receiver (decode once) */
    bool follow_lost = false; /* following: the leader has no picture (its share_lost), the splash is up */
    uint64_t codec_copy_at = 0;
    char codec_copied[512] = ""; /* the leader's out<n>.codec as last copied to ours */
    int rtp_probe = -1; /* display in standby, RTP stream: a socket to notice its packets */

    while (running) {
        uint64_t now = now_ms();
        if (!recv && hx_mode) {
            hwdec_close(o, &hw);
            hx_mode = false;
        }
        if (!recv && *o->share_src)
            share_release(o); /* our receiver is gone: the outputs following it search on their own */

        /* Following another output's receiver: its frames and audio come to this output by themselves.
         * Stop when it stops receiving, this display goes away or this output gets another stream. */
        if (following) {
            char src[256] = "", url[128] = "", vid[64] = "", lead_src[256] = "";
            int lead_n = 0;
            bool lost = false;
            pthread_mutex_lock(&share_mu);
            struct output *L = o->leader;
            if (L) {
                lead_n = L->n;
                snprintf(lead_src, sizeof lead_src, "%s", L->share_src);
                snprintf(url, sizeof url, "%s", L->share_url);
                snprintf(vid, sizeof vid, "%s", L->share_video);
                lost = L->share_lost;
            }
            pthread_mutex_unlock(&share_mu);
            stream_shown(lead_src, src, sizeof src); /* an SRT stream's passphrase isn't shown */
            pthread_mutex_lock(&o->lock);
            bool use = o->usable;
            pthread_mutex_unlock(&o->lock);
            int sw = 0;
            if (L && use && now - switch_check >= 300) {
                switch_check = now;
                sw = switch_poll(o, &switch_seen);
            }
            if (L && use && !sw) {
                /* An RTP or SRT leader waits on when its stream stops: the splash here too until it is back. */
                if (lost && !follow_lost)
                    request_splash(o);
                follow_lost = lost;
                if (lost)
                    status_set(o, "searching", "", "", "");
                else
                    status_set(o, on_backup ? "playing (backup)" : "playing", src, url, vid);
                if (now - codec_copy_at >= 1000) { /* the leader checks the codec: show its answer here too */
                    codec_copy_at = now;
                    char path[64], buf[512] = "";
                    snprintf(path, sizeof path, RUN_DIR "/out%d.codec", lead_n);
                    FILE *f = fopen(path, "r");
                    if (f) {
                        buf[fread(buf, 1, sizeof buf - 1, f)] = 0;
                        fclose(f);
                    }
                    if (*buf && strcmp(buf, codec_copied)) {
                        snprintf(path, sizeof path, RUN_DIR "/out%d.codec", o->n);
                        write_file_atomic(path, buf);
                        snprintf(codec_copied, sizeof codec_copied, "%s", buf);
                    }
                }
                usleep(50000);
                continue;
            }
            share_leave(o);
            following = false;
            codec_copied[0] = 0;
            audio_close(o);
            if (audio_on)
                audio_info(o, "");
            search_since = now;
            failed_src[0] = 0;
            if (!L) {
                LOG("ndi: output %d: the receiver it showed stopped", o->n);
                if (*o->backup) {
                    splash_at = now + 6000; /* hold the picture while the other stream takes over */
                    if (!on_backup)
                        search_since = now - 3000;
                } else {
                    request_splash(o);
                }
            } else if (sw) {
                splash_at = now + 6000; /* keep the picture until the new stream's first frame */
                if (sw == 2 && find) {
                    snprintf(extra_ips, sizeof extra_ips, "%s%s%s", extra, *o->source_ip && *extra ? "," : "",
                             o->source_ip);
                    ndi->find_destroy(find);
                    find = NULL;
                }
            }
            on_backup = false;
            status_set(o, "searching", "", "", "");
            continue;
        }
        bool usable;
        pthread_mutex_lock(&o->lock);
        usable = o->usable;
        pthread_mutex_unlock(&o->lock);

        /* Display in standby: keep looking for our stream, and wake the display when it is there. */
        bool standby;
        pthread_mutex_lock(&o->lock);
        standby = !usable && o->standby;
        pthread_mutex_unlock(&o->lock);
        /* A switch while the display sleeps: what is looked for from now on is the new stream. */
        if (standby && now - switch_check >= 300) {
            switch_check = now;
            int sw = switch_poll(o, &switch_seen);
            if (sw && rtp_probe >= 0) {
                close(rtp_probe);
                rtp_probe = -1;
            }
            if (sw == 2 && find) {
                snprintf(extra_ips, sizeof extra_ips, "%s%s%s", extra, *o->source_ip && *extra ? "," : "",
                         o->source_ip);
                ndi->find_destroy(find);
                find = NULL;
            }
        }
        uint32_t rtp_group;
        int rtp_port;
        bool rtp = rtp_url(o->target, &rtp_group, &rtp_port), srt_ = !strncasecmp(o->target, "srt://", 6);
        if ((!standby || !rtp) && rtp_probe >= 0) {
            close(rtp_probe);
            rtp_probe = -1;
        }
        if (standby && srt_) { /* an SRT stream: wake as soon as its sender is there */
            status_set(o, "standby (display off)", "", "", "");
            if (srt_probe(o)) {
                pthread_mutex_lock(&o->lock);
                o->wake_request = true;
                pthread_mutex_unlock(&o->lock);
                wake();
                usleep(500000);
            }
            continue;
        }
        if (standby && rtp) { /* an RTP stream: wake as soon as its packets arrive */
            if (rtp_probe < 0)
                rtp_probe = rtp_socket(rtp_group, rtp_port);
            status_set(o, "standby (display off)", "", "", "");
            struct pollfd pf = { .fd = rtp_probe, .events = POLLIN };
            bool found = false;
            if (rtp_probe >= 0 && poll(&pf, 1, 500) > 0) {
                struct sockaddr_in from;
                socklen_t fl = sizeof from;
                uint8_t b[2048];
                while (recvfrom(rtp_probe, b, sizeof b, 0, (struct sockaddr *)&from, &fl) >= 0)
                    found |= rtp_from_ok(o, &from);
            } else if (rtp_probe < 0) {
                usleep(500000);
            }
            if (found) {
                pthread_mutex_lock(&o->lock);
                o->wake_request = true;
                pthread_mutex_unlock(&o->lock);
                wake();
                usleep(500000);
            }
            continue;
        }
        if (standby) {
            if (!find) { /* discovery may have been restarted just before the display went off */
                NDIlib_find_create_t fc = { .show_local_sources = true, .p_groups = NULL,
                                            .p_extra_ips = *extra_ips ? extra_ips : NULL };
                find = ndi->find_create_v2(&fc);
                find_created = last_match = now;
                if (!find) {
                    usleep(1000000);
                    continue;
                }
            }
            if (recv) {
                ndi->recv_destroy(recv);
                recv = NULL;
                audio_close(o);
            }
            status_set(o, "standby (display off)", "", "", "");
            uint32_t count = 0;
            const NDIlib_source_t *srcs = ndi->find_get_current_sources(find, &count);
            if (sources_owner(o))
                sources_publish(srcs, count);
            bool found = find_primary(o, srcs, count, "", "") != NULL;
            for (uint32_t i = 0; i < count && !found && *o->backup; i++)
                found = srcs[i].p_ndi_name && name_matches(srcs[i].p_ndi_name, o->backup, "");
            if (found) {
                pthread_mutex_lock(&o->lock);
                o->wake_request = true;
                pthread_mutex_unlock(&o->lock);
                wake();
            }
            usleep(500000);
            continue;
        }

        /* No monitor on this output: don't receive anything. */
        if (!usable) {
            if (recv) {
                LOG("ndi: output %d: monitor gone, disconnecting %s", o->n, cur_src);
                ndi->recv_destroy(recv);
                recv = NULL;
                audio_close(o);
                if (audio_on)
                    audio_info(o, "");
            }
            status_set(o, "no monitor", "", "", "");
            /* Still discover for the web UI's source list, so a stream can be picked before a monitor is
             * plugged in. */
            if (sources_owner(o) && !access("/run/avahi-daemon/socket", F_OK)) {
                if (!find) {
                    NDIlib_find_create_t fc = { .show_local_sources = true, .p_groups = NULL,
                                                .p_extra_ips = *extra_ips ? extra_ips : NULL };
                    find = ndi->find_create_v2(&fc);
                    find_created = last_match = now;
                }
                if (find && now - last_sources >= 2000) {
                    uint32_t count = 0;
                    const NDIlib_source_t *srcs = ndi->find_get_current_sources(find, &count);
                    sources_publish(srcs, count);
                    last_sources = now;
                }
            }
            usleep(300000);
            continue;
        }

        /* Live switch to another stream: keep the picture until the new one's first frame (max 6 s). */
        if (now - switch_check >= 300) {
            switch_check = now;
            int sw = switch_poll(o, &switch_seen);
            if (sw) {
                if (recv) {
                    ndi->recv_destroy(recv);
                    recv = NULL;
                    audio_close(o);
                    if (got_frame)
                        splash_at = now + 6000;
                    else
                        request_splash(o);
                }
                on_backup = false;
                search_since = now;
                failed_src[0] = 0;
                status_set(o, "searching", "", "", "");
                if (sw == 2 && find) {
                    snprintf(extra_ips, sizeof extra_ips, "%s%s%s", extra, *o->source_ip && *extra ? "," : "",
                             o->source_ip);
                    ndi->find_destroy(find);
                    find = NULL;
                }
            }
        }

        /* A finder made before the device had an address (at boot, before the link is up) asks the
         * network again only after several seconds: make a new one as soon as there is an address. */
        if (find && find_no_ip && now - ip_check >= 250) {
            char ip[64];
            ip_check = now;
            read_ip(ip, sizeof ip);
            if (strcmp(ip, "no network")) {
                LOG("ndi: output %d: network up (%s), restarting discovery", o->n, ip);
                ndi->find_destroy(find);
                find = NULL;
            }
        }

        /* Discovery needs avahi; give it up to 20 s to appear after boot. */
        if (!find) {
            if (access("/run/avahi-daemon/socket", F_OK) && now - start_ms < 20000) {
                status_set(o, "waiting for network", "", "", "");
                usleep(100000);
                continue;
            }
            NDIlib_find_create_t fc = { .show_local_sources = true, .p_groups = NULL,
                                        .p_extra_ips = *extra_ips ? extra_ips : NULL };
            find = ndi->find_create_v2(&fc);
            find_created = last_match = now;
            last_count = UINT32_MAX;
            char ip[64];
            read_ip(ip, sizeof ip);
            find_no_ip = !strcmp(ip, "no network");
            if (!find) {
                LOG("ndi: output %d: cannot create finder", o->n);
                usleep(1000000);
                continue;
            }
        }

        /* Keep the visible-sources list fresh for the web UI while playing too. */
        if (recv && now - last_sources >= 2000) {
            uint32_t count = 0;
            const NDIlib_source_t *srcs = ndi->find_get_current_sources(find, &count);
            if (sources_owner(o))
                sources_publish(srcs, count);
            last_sources = now;
            /* The sender restarted and our stream now has another address (its inputs can come back on
             * each other's ports): the receiver would reconnect to the old one, i.e. to another stream.
             * Discovery can list a restarted sender at its old and new address for a while, and pictures
             * arriving don't prove which stream they are (the NDI library only echoes the name asked for).
             * So it moves at once, as before, but doesn't go back to the address it just left while the new
             * one delivers pictures, nor in the first 15 s after the move (an HX sender can take 6-7 s to send
             * the new connection its first frame): else it hopped between the two, reconnecting every couple
             * of seconds. A new address with no picture after that may be left again, and so may one that
             * discovery no longer lists for our stream. The history is this stream's only (left_src). */
            if (left_at && (now - left_at > 120000 || strcmp(left_src, cur_src)))
                left_url[0] = 0;
            bool listed = false;
            for (uint32_t i = 0; i < count && !listed; i++)
                listed = srcs[i].p_ndi_name && !strcmp(srcs[i].p_ndi_name, cur_src) && srcs[i].p_url_address &&
                         !strcmp(srcs[i].p_url_address, cur_url);
            bool keep = listed && ((got_frame && now - last_frame <= 5000) || (left_at && now - left_at < 15000));
            const char *moved = NULL;
            for (uint32_t i = 0; i < count && !moved; i++)
                if (srcs[i].p_ndi_name && !strcmp(srcs[i].p_ndi_name, cur_src) && srcs[i].p_url_address && *cur_url &&
                    strcmp(srcs[i].p_url_address, cur_url) && !(keep && !strcmp(srcs[i].p_url_address, left_url)))
                    moved = srcs[i].p_url_address;
            if (moved) {
                LOG("ndi: output %d: %s moved from %s to %s, reconnecting", o->n, cur_src, cur_url, moved);
                snprintf(left_url, sizeof left_url, "%s", cur_url);
                snprintf(left_src, sizeof left_src, "%s", cur_src);
                left_at = now;
                ndi->recv_destroy(recv);
                recv = NULL;
            }
            if (!recv) {
                audio_close(o);
                splash_at = now + 6000; /* keep the picture until the stream's first frame */
                search_since = now;
                continue;
            }
            /* Our stream is one of this device's inputs again (pindi-sender restarted): take it from there. */
            char lpath[64];
            if (!on_backup && local_find(o, lpath, sizeof lpath)) {
                LOG("ndi: output %d: %s is this device's own input, showing it directly", o->n, cur_src);
                ndi->recv_destroy(recv);
                recv = NULL;
                audio_close(o);
                continue;
            }
        }

        if (!recv && (rtp || srt_)) { /* H.264 over RTP or SRT, not NDI */
            /* Shared by outputs with the same stream (passphrase included) and source IP. */
            char shown[sizeof o->target];
            stream_shown(o->target, shown, sizeof shown);
            struct output *L = share_claim(o, o->target, "", o->source_ip, -1);
            if (L) {
                LOG("%s: output %d: %s is already received by output %d, showing it from there (decoded once)",
                    rtp ? "rtp" : "srt", o->n, shown, L->n);
                following = true;
                follow_lost = false;
                on_backup = false;
                search_since = 0;
                splash_at = 0;
                continue;
            }
            int sw = rtp ? rtp_play(o, &switch_seen, find, audio_on, stats_ms, splash_at)
                         : srt_play(o, &switch_seen, find, audio_on, stats_ms, splash_at, o->target, NULL, false);
            share_release(o);
            now = now_ms();
            if (audio_on)
                audio_info(o, "");
            splash_at = 0;
            if (sw) {
                splash_at = now + 6000; /* keep the picture until the new stream's first frame */
                search_since = now;
                failed_src[0] = 0;
                status_set(o, "searching", "", "", "");
                if (sw == 2 && find) {
                    snprintf(extra_ips, sizeof extra_ips, "%s%s%s", extra, *o->source_ip && *extra ? "," : "",
                             o->source_ip);
                    ndi->find_destroy(find);
                    find = NULL;
                }
            } else {
                request_splash(o);
            }
            continue;
        }

        if (!recv) {
            /* One of this device's own capture inputs: straight from pindi-sender, not over NDI. */
            char lpath[64];
            if (local_find(o, lpath, sizeof lpath)) {
                int sw = local_play(o, lpath, &switch_seen, find, audio_on, stats_ms);
                now = now_ms();
                if (audio_on)
                    audio_info(o, "");
                if (sw) {
                    splash_at = now + 6000; /* keep the picture until the new stream's first frame */
                    search_since = now;
                    failed_src[0] = 0;
                    status_set(o, "searching", "", "", "");
                    if (sw == 2 && find) {
                        snprintf(extra_ips, sizeof extra_ips, "%s%s%s", extra, *o->source_ip && *extra ? "," : "",
                                 o->source_ip);
                        ndi->find_destroy(find);
                        find = NULL;
                    }
                } else {
                    request_splash(o);
                }
                continue;
            }
            if (!search_since)
                search_since = now;
            /* With a backup, the last picture stays up while it takes over (at most 6 s). */
            if (splash_at && now >= splash_at) {
                request_splash(o);
                splash_at = 0;
            }
            status_set(o, "searching", "", "", "");
            ndi->find_wait_for_sources(find, 250);
            uint32_t count = 0;
            const NDIlib_source_t *srcs = ndi->find_get_current_sources(find, &count);
            sources_publish(srcs, count);
            if (count != last_count && sources_owner(o)) {
                LOG("ndi: %u source(s) visible", count);
                for (uint32_t i = 0; i < count && i < 20; i++)
                    LOG("ndi:   %s", srcs[i].p_ndi_name);
                if (count > 20)
                    LOG("ndi:   ... and %u more", count - 20);
            }
            last_count = count;
            /* The move history only counts for the stream it is about (the target may have changed since). */
            bool same = *left_url && now - left_at <= 120000 && name_matches(left_src, o->target, o->alt);
            const NDIlib_source_t *pick = find_primary(o, srcs, count, failed_src, same ? left_url : "");
            bool backup = false;
            /* The main stream gets 3 s to appear before the backup is used. */
            if (!pick && *o->backup && now - search_since >= 3000) {
                for (uint32_t i = 0; i < count && !pick; i++)
                    if (srcs[i].p_ndi_name && name_matches(srcs[i].p_ndi_name, o->backup, "") &&
                        strcmp(srcs[i].p_ndi_name, failed_src))
                        pick = &srcs[i];
                backup = pick != NULL;
            }
            if (pick) {
                /* Another output already receives it: show its frames instead of decoding it again (only one that
                 * takes PiNDI offers the same way: else a low-delay output could be shown SRT through the other). */
                struct output *L = share_claim(o, pick->p_ndi_name, pick->p_url_address ? pick->p_url_address : "",
                                               "", (int)bandwidth + (offer_ok ? 100 + transport : 0));
                if (L) {
                    LOG("ndi: output %d: %s is already received by output %d, showing it from there (decoded once)",
                        o->n, pick->p_ndi_name, L->n);
                    following = true;
                    follow_lost = false;
                    on_backup = backup;
                    search_since = 0;
                    splash_at = 0;
                    last_match = now;
                    continue;
                }
                NDIlib_recv_create_v3_t rc = {
                    .source_to_connect_to = *pick,
                    .color_format = color,
                    /* SRT only: NDI just to find the sender and read its offer */
                    .bandwidth = transport == TR_SRT ? NDIlib_recv_bandwidth_metadata_only : bandwidth,
                    .allow_video_fields = false,
                    .p_ndi_recv_name = recv_name,
                };
                snprintf(cur_src, sizeof cur_src, "%s", pick->p_ndi_name);
                snprintf(cur_url, sizeof cur_url, "%s", pick->p_url_address ? pick->p_url_address : "");
                recv = ndi->recv_create_v3(&rc);
                if (recv && hx_mode) { /* a new connection starts with the NDI library's decoding */
                    hwdec_close(o, &hw);
                    hx_mode = false;
                }
                if (recv) {
                    LOG("ndi: output %d: connecting to %s (%s)%s", o->n, cur_src, cur_url,
                        backup ? " - main stream unavailable, using the backup" : "");
                    on_backup = backup;
                    search_since = 0;
                    primary_check = now;
                    if (strcmp(cur_src, last_src))
                        o->au.extra_ms = o->au.logged_rate = 0; /* another sender: start afresh */
                    snprintf(last_src, sizeof last_src, "%s", cur_src);
                    status_set(o, "connecting", cur_src, cur_url, "");
                    recv_start = now;
                    last_alive = now + 5000; /* grace period for the first connection */
                    got_frame = false;
                } else {
                    LOG("ndi: output %d: cannot create receiver for %s", o->n, cur_src);
                    snprintf(failed_src, sizeof failed_src, "%s", cur_src);
                    share_release(o);
                }
                last_match = now;
            } else if (now - last_match > 30000 && now - find_created > 30000) {
                /* Nothing for a while: restart discovery in case the network changed. */
                LOG("ndi: output %d: no match for 30 s, restarting discovery", o->n);
                ndi->find_destroy(find);
                find = NULL;
            }
            continue;
        }

        /* On the backup: switch back as soon as the main stream is there again. The backup's last
         * picture stays up until the main stream's first frame. */
        if (on_backup && now - primary_check >= 2000) {
            primary_check = now;
            uint32_t count = 0;
            const NDIlib_source_t *srcs = ndi->find_get_current_sources(find, &count);
            if (find_primary(o, srcs, count, "", "")) {
                LOG("ndi: output %d: main stream %s is back, leaving the backup", o->n, o->target);
                ndi->recv_destroy(recv);
                recv = NULL;
                audio_close(o);
                on_backup = false;
                splash_at = now + 6000;
                continue;
            }
        }

        NDIlib_video_frame_v2_t v;
        NDIlib_audio_frame_v3_t a;
        /* HX: never wait on the decoder (NDI drops frames it can't hand over, which breaks the H.264
         * references); while pictures are in flight, come back every few ms to collect them. */
        int wait = !hx_mode ? 100 : hw.fed > hw.decoded ? 4 : 20;
        NDIlib_metadata_frame_t md;
        NDIlib_frame_type_e t = ndi->recv_capture_v3(recv, &v, audio_on ? &a : NULL, &md, wait);
        uint64_t recv_us = clock_us(CLOCK_MONOTONIC);
        now = now_ms();
        bool hx_leave = false;
        if (t == NDIlib_frame_type_video) {
            if (!got_frame) {
                LOG("ndi: output %d: first frame after %llu ms (%dx%d)", o->n,
                    (unsigned long long)(now - recv_start), v.xres, v.yres);
                if (hx_decode && !hx_mode)
                    codec_probe_start(o, bandwidth, cur_src, cur_url, 0);
            }
            bool shown = true;
            if (!hx_mode) {
                shown = post_frame(o, &v, recv_us);
            } else if (!codec_is_h264((uint32_t)v.FourCC)) {
                LOG("video: output %d: %s no longer sends H.264", o->n, cur_src);
                hx_leave = true;
            } else if (!hwdec_feed(o, &hw, &v, recv_us)) {
                snprintf(hw_failed, sizeof hw_failed, "%s", cur_src);
                hx_leave = true;
            }
            last_w = v.xres;
            last_h = v.yres;
            char vid[64];
            snprintf(vid, sizeof vid, "%dx%d %.2f fps", v.xres, v.yres,
                     v.frame_rate_D ? (double)v.frame_rate_N / v.frame_rate_D : 0.0);
            status_set(o, !shown ? "cannot display (too big)" : on_backup ? "playing (backup)" : "playing", cur_src,
                       cur_url, vid);
            if (strcmp(vid, o->share_video)) {
                pthread_mutex_lock(&share_mu);
                snprintf(o->share_video, sizeof o->share_video, "%s", vid);
                pthread_mutex_unlock(&share_mu);
            }
            splash_at = 0;
            ndi->recv_free_video_v2(recv, &v);
            got_frame = true;
            last_frame = last_alive = now;
            failed_src[0] = 0;
        }
        if (t == NDIlib_frame_type_audio) {
            audio_play(o, &a);
            share_audio(o, &a);
            ndi->recv_free_audio_v3(recv, &a);
        }
        if (t == NDIlib_frame_type_metadata) {
            /* A PiNDI sender's offer comes with each connection: (re)try it at once. */
            char url[96];
            if (offer_ok && offer_parse(md.p_data, cur_url, url, sizeof url)) {
                if (strcmp(url, offer_url) || strcmp(cur_src, offer_src)) { /* a new offer: tried at once */
                    LOG("ndi: output %d: %s offers H.264 over SRT (%s)", o->n, cur_src, url);
                    offer_warned = false;
                    offer_fails = 0;
                    offer_retry_at = now;
                } /* the same one again (NDI reconnected): when its wait after a failure is over */
                snprintf(offer_url, sizeof offer_url, "%s", url);
                snprintf(offer_src, sizeof offer_src, "%s", cur_src);
            }
            ndi->recv_free_metadata(recv, &md);
        }

        /* The offer: checked on the side (NDI goes on meanwhile), then taken while it works. */
        int pr = offer_probe_reap(&probe);
        bool offered = offer_ok && !on_backup && *offer_url && !strcmp(offer_src, cur_src);
        if (offered && pr < 0 && !strcmp(probe.url, offer_url)) {
            if (!offer_warned)
                LOG("ndi: output %d: H.264 over SRT from %s is not available (its places are taken, or it can't "
                    "be reached)%s", o->n, cur_src, transport == TR_SRT ? "" : ": staying on NDI");
            offer_warned = true;
            offer_retry_at = now + (transport == TR_SRT ? 3000 : 60000);
            if (transport == TR_SRT)
                status_set(o, "waiting: H.264 over SRT from this source is not available (all its places taken?)",
                           cur_src, cur_url, "");
        } else if (offered && pr > 0 && !strcmp(probe.url, offer_url)) {
            LOG("ndi: output %d: taking %s as H.264 over SRT from %s", o->n, cur_src, offer_url);
            offer_warned = false;
            ndi->recv_destroy(recv);
            recv = NULL;
            if (hx_mode) {
                hwdec_close(o, &hw);
                hx_mode = false;
            }
            audio_close(o);
            char shown[300];
            snprintf(shown, sizeof shown, "%s (H.264 over SRT)", cur_src);
            uint64_t began = now;
            int sw = srt_play(o, &switch_seen, find, audio_on, stats_ms, now + 6000, offer_url, shown, true);
            share_release(o);
            now = now_ms();
            if (audio_on)
                audio_info(o, "");
            splash_at = now + 6000; /* keep the picture until the next stream's first frame */
            search_since = now;
            if (sw > 0) {
                failed_src[0] = 0;
                status_set(o, "searching", "", "", "");
                if (sw == 2 && find) {
                    snprintf(extra_ips, sizeof extra_ips, "%s%s%s", extra, *o->source_ip && *extra ? "," : "",
                             o->source_ip);
                    ndi->find_destroy(find);
                    find = NULL;
                }
            } else if (sw < 0) {
                /* One that played a while had a good run (the sender restarted...); one that failed at once will
                 * likely fail again: wait longer each time, so the picture isn't broken off over and over. */
                offer_fails = now - began > 60000 ? 0 : offer_fails < 4 ? offer_fails + 1 : 4;
                uint64_t delay = (transport == TR_SRT ? 3000ULL : 60000ULL) << (offer_fails ? offer_fails - 1 : 0);
                LOG("ndi: output %d: H.264 over SRT from %s stopped: %s in %llu s", o->n, cur_src,
                    transport == TR_SRT ? "trying again" : "back to NDI, trying SRT again",
                    (unsigned long long)(delay / 1000));
                offer_retry_at = now + delay;
            } else {
                request_splash(o);
                splash_at = 0;
            }
            continue;
        } else if (offered && !probe.on && now >= offer_retry_at) {
            snprintf(probe.url, sizeof probe.url, "%s", offer_url);
            probe.result = 0;
            probe.on = !pthread_create(&probe.thr, NULL, offer_probe_thread, &probe);
            if (!probe.on)
                offer_retry_at = now + 5000;
        }
        if (transport == TR_SRT && !offered && now - recv_start > 5000 && now - offer_said > 2000) {
            status_set(o, "waiting: no H.264 over SRT from this source (Transport is SRT only)", cur_src, cur_url,
                       "");
            offer_said = now;
        }

        if (hx_mode && !hx_leave) {
            hwdec_poll(o, &hw, 0);
            if (hw.need_key && ndi_request_keyframe && now - key_asked > 1000) {
                ndi_request_keyframe(recv); /* don't wait for the sender's next one */
                key_asked = now;
            }
        }
        /* H.264 from the sender (the format check says so): switch to the hardware decoder; back to the
         * NDI library's decoding when the sender changes codec or the hardware decoder fails. */
        bool to_hx = false;
        if (!hx_mode && got_frame && *hw_dev && o->has_nv12 && strcmp(hw_failed, cur_src)) {
            pthread_mutex_lock(&o->lock);
            to_hx = o->probe_codec && !strcmp(o->probe_codec, "NDI|HX (H.264)") && !strcmp(o->probe_src, cur_src);
            o->probe_codec = to_hx ? NULL : o->probe_codec;
            pthread_mutex_unlock(&o->lock);
        }
        if (to_hx || hx_leave) {
            NDIlib_recv_create_v3_t rc = {
                .source_to_connect_to = { .p_ndi_name = cur_src, .p_url_address = *cur_url ? cur_url : NULL },
                .color_format = to_hx ? (NDIlib_recv_color_format_e)302 /* compressed_v3: SpeedHQ, H.264 */ : color,
                .bandwidth = bandwidth,
                .allow_video_fields = false,
                .p_ndi_recv_name = recv_name,
            };
            if (hx_leave)
                hwdec_close(o, &hw);
            NDIlib_recv_instance_t r2 = NULL;
            if (to_hx && !hwdec_open(o, &hw, hw_dev, last_w, last_h))
                snprintf(hw_failed, sizeof hw_failed, "%s", cur_src);
            else
                r2 = ndi->recv_create_v3(&rc);
            if (r2) {
                ndi->recv_destroy(recv);
                recv = r2;
                hx_mode = to_hx;
                key_asked = 0;
                if (to_hx) {
                    char buf[512], path[64];
                    snprintf(buf, sizeof buf, "source=%s\ncodec=NDI|HX (H.264), hardware decoded\n", cur_src);
                    snprintf(path, sizeof path, RUN_DIR "/out%d.codec", o->n);
                    write_file_atomic(path, buf);
                }
                last_alive = now + 5000;
                if (!to_hx && hx_decode)
                    codec_probe_start(o, bandwidth, cur_src, cur_url, 0); /* which codec now? */
            } else if (to_hx) {
                hwdec_close(o, &hw);
            } else { /* no receiver for the NDI library's decoding: reconnect from scratch */
                ndi->recv_destroy(recv);
                recv = NULL;
                hx_mode = false;
            }
            if (!recv)
                continue;
        }
        /* As in the local feed: last_frame can be a millisecond after now, so not now - last_frame. */
        if (audio_on && got_frame && o->au.last_frame + 3000 < now && now - recv_start > 3000) {
            audio_close(o); /* stream without audio, or it stopped */
            audio_info(o, "no audio in this stream");
        }
        int conns = ndi->recv_get_no_connections(recv);
        if (conns > 0 && now > last_alive)
            last_alive = now;
        /* The sender came back (e.g. restarted with another codec): the NDI library reconnects by itself,
         * so check the codec again, or HX would stay decoded in software. A reconnect within a minute of
         * the last check (a flaky link drops often) is checked when that minute is up, not forgotten. */
        if (conns > 0 && prev_conns == 0 && got_frame && !hx_mode && hx_decode)
            recheck = true;
        /* A reconnect too quick to see (conns never 0) is caught by its symptom: frames dropped while the
         * NDI library decodes, which is what H.264 decoded in software does on a Pi 3/4. */
        if (!hx_mode && hx_decode && *hw_dev && got_frame && now - drop_check >= 2000) {
            NDIlib_recv_performance_t total, dropped;
            ndi->recv_get_performance(recv, &total, &dropped);
            if (drop_check && dropped.video_frames > drops_seen)
                recheck = true;
            drops_seen = dropped.video_frames;
            drop_check = now;
        }
        if (recheck && (hx_mode || (conns > 0 && codec_probe_start(o, bandwidth, cur_src, cur_url, 60000))))
            recheck = false;
        /* A check that saw no picture is tried again (every 20 s at most): else an HX stream stays on the
         * NDI library's software decoding for good, a few fps on a Pi 3. */
        if (hx_decode && !hx_mode && got_frame) {
            pthread_mutex_lock(&o->lock);
            bool unknown = !o->probing && strcmp(o->probe_src, cur_src);
            pthread_mutex_unlock(&o->lock);
            if (unknown)
                codec_probe_start(o, bandwidth, cur_src, cur_url, 20000);
        }
        prev_conns = conns;

        if (stats_ms > 0 && now - last_stats >= (uint64_t)stats_ms) {
            NDIlib_recv_performance_t total, dropped;
            ndi->recv_get_performance(recv, &total, &dropped);
            LOG("ndi: output %d stats %s: connections %d, video frames %lld received, %lld dropped", o->n,
                cur_src, conns, (long long)total.video_frames, (long long)dropped.video_frames);
            if (hx_mode)
                LOG("video: output %d: hardware decoder: %llu frames in, %llu decoded%s", o->n,
                    (unsigned long long)hw.fed, (unsigned long long)hw.decoded,
                    hw.need_key ? ", waiting for a keyframe" : "");
            if (o->au.frames)
                LOG("audio: output %d: %llu frames, %llu samples in (%.0f/s), %llu not played, %llu underruns, "
                    "longest gap %llu ms", o->n, (unsigned long long)o->au.frames, (unsigned long long)o->au.in,
                    o->au.in * 1000.0 / (now - last_stats + 1), (unsigned long long)o->au.dropped,
                    (unsigned long long)o->au.xruns, (unsigned long long)o->au.max_gap);
            o->au.frames = o->au.in = o->au.dropped = o->au.xruns = o->au.max_gap = 0;
            last_stats = now;
        }

        if (got_frame && frame_timeout > 0 && now - last_frame > (uint64_t)frame_timeout &&
            strcmp(o->st.state, "connected, no frames")) {
            LOG("ndi: output %d: no frames for %d ms, showing splash", o->n, frame_timeout);
            request_splash(o);
            status_set(o, "connected, no frames", cur_src, cur_url, "");
        }
        if (t == NDIlib_frame_type_error || (now > last_alive && now - last_alive > 3000)) {
            LOG("ndi: output %d: lost %s", o->n, cur_src);
            if (!got_frame)
                snprintf(failed_src, sizeof failed_src, "%s", cur_src);
            ndi->recv_destroy(recv);
            recv = NULL;
            if (*o->backup && got_frame) {
                splash_at = now + 6000; /* hold the picture while the other stream takes over */
                if (!on_backup)
                    search_since = now - 3000; /* the main stream just went: no grace period */
            } else {
                request_splash(o);
            }
            on_backup = false;
            audio_close(o);
            if (audio_on)
                audio_info(o, "");
        }
    }
    share_release(o);
    share_leave(o);
    hwdec_close(o, &hw);
    if (probe.on)
        pthread_join(probe.thr, NULL);
    if (rtp_probe >= 0)
        close(rtp_probe);
    if (recv)
        ndi->recv_destroy(recv);
    audio_close(o);
    if (find)
        ndi->find_destroy(find);
    return NULL;
}
