// main.c — mediasoup SFU 推流/订阅示例程序。
// 支持 --role pub|sub|both、--file 本地文件循环推流、--watch 成员过滤与 --duration 定时退出。
// 退出码：0=正常，1=初始化失败，2=WS 连接失败，3=join 失败，4~8=publish 阶段失败，
// 9=订阅启动失败，10=--duration 模式下媒体收发断言失败。

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"

#include "ms_publisher.h"
#include "ms_signaling.h"
#include "ms_subscriber.h"

#include "platform/plat_thread.h"
#include "platform/plat_time.h"
#include "xrtc.h"

static volatile int g_stop = 0;

static void on_signal(int sig) {
    (void)sig;
    g_stop = 1;
}

#define MAX_PRODUCERS 8
#define MAX_WATCH 8
#define STR_LEN 64

typedef struct CliArgs {
    char server[256];
    char room[STR_LEN];
    char name[STR_LEN];
    char role[8]; // pub | sub | both
    char token[128];
    char input_file[512];
    bool send_video;
    bool send_audio;
    char watch[MAX_WATCH][STR_LEN];
    uint32_t watch_count;
    int duration_sec;
} CliArgs;

static void print_usage(const char *prog) {
    printf("用法: %s [--server ws://ip:28000/ws] [--room test] [--name c1]\n"
           "          [--role pub|sub|both] [--token xrtc] [--file x.mp4]\n"
           "          [--no-video] [--no-audio] [--watch name]...\n"
           "          [--duration 秒]\n",
           prog);
}

// 取参数值：支持 "--key value" 与 "--key=value" 两种形态。
static const char *arg_value(int argc, char **argv, const char *key,
                             const char *def) {
    const size_t klen = strlen(key);
    for (int i = 1; i < argc; ++i) {
        const char *a = argv[i];
        if (strcmp(a, key) == 0 && i + 1 < argc)
            return argv[i + 1];
        if (strncmp(a, key, klen) == 0 && a[klen] == '=')
            return a + klen + 1;
    }
    return def;
}

static bool has_flag(int argc, char **argv, const char *flag) {
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], flag) == 0)
            return true;
    }
    return false;
}

static void copy_arg(char *dst, uint32_t cap, const char *src) {
    snprintf(dst, cap, "%s", src);
}

// cJSON 封装的取字符串字段（顶层扁平对象）。
static bool json_get_string(const char *json, const char *key, char *out,
                            uint32_t cap) {
    cJSON *d = cJSON_Parse(json);
    if (d == NULL)
        return false;
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(d, key);
    const bool ok = cJSON_IsString(v);
    if (ok)
        snprintf(out, cap, "%s", v->valuestring);
    cJSON_Delete(d);
    return ok;
}

int main(int argc, char **argv) {
    signal(SIGINT, on_signal);
#ifdef SIGTERM
    signal(SIGTERM, on_signal);
#endif

    if (has_flag(argc, argv, "--help")) {
        print_usage(argv[0]);
        return 0;
    }

    CliArgs args;
    memset(&args, 0, sizeof(args));
    copy_arg(args.server, sizeof(args.server),
             arg_value(argc, argv, "--server", "ws://127.0.0.1:28000/ws"));
    copy_arg(args.room, sizeof(args.room),
             arg_value(argc, argv, "--room", "test"));
    copy_arg(args.name, sizeof(args.name),
             arg_value(argc, argv, "--name", "c1"));
    copy_arg(args.role, sizeof(args.role),
             arg_value(argc, argv, "--role", "pub"));
    copy_arg(args.token, sizeof(args.token),
             arg_value(argc, argv, "--token", "xrtc"));
    copy_arg(args.input_file, sizeof(args.input_file),
             arg_value(argc, argv, "--file", ""));
    args.send_video = !has_flag(argc, argv, "--no-video");
    args.send_audio = !has_flag(argc, argv, "--no-audio");
    args.duration_sec = atoi(arg_value(argc, argv, "--duration", "0"));
    // 可重复 --watch。
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--watch") == 0 && i + 1 < argc &&
            args.watch_count < MAX_WATCH) {
            copy_arg(args.watch[args.watch_count], STR_LEN, argv[i + 1]);
            ++args.watch_count;
        }
    }

    const bool want_pub =
        strcmp(args.role, "pub") == 0 || strcmp(args.role, "both") == 0;
    const bool want_sub =
        strcmp(args.role, "sub") == 0 || strcmp(args.role, "both") == 0;
    if (!want_pub && !want_sub) {
        fprintf(stderr, "--role must be pub|sub|both, got: %s\n", args.role);
        return 1;
    }

    if (!xrtc_init()) {
        fprintf(stderr, "xrtc_init failed\n");
        return 1;
    }

    int exit_code = 0;
    char err[160];
    char self_peer_id[STR_LEN] = {0};
    MsPublisher *pub = NULL;
    MsSubscriber *sub = NULL;
    char producer_ids[MAX_PRODUCERS][STR_LEN];
    uint32_t producer_count = 0;

    MsSignaling *sig = ms_signaling_create(args.server);
    if (sig == NULL) {
        fprintf(stderr, "bad server url: %s\n", args.server);
        xrtc_deinit();
        return 2;
    }
    if (!ms_signaling_connect(sig, err, sizeof(err))) {
        fprintf(stderr, "connect failed: %s\n", err);
        ms_signaling_destroy(sig);
        xrtc_deinit();
        return 2;
    }
    printf("[client] connected to %s as role=%s\n", args.server, args.role);

    // join（token 为 base64url 字符集，经 cJSON 转义安全）。
    {
        cJSON *body = cJSON_CreateObject();
        cJSON_AddStringToObject(body, "roomId", args.room);
        cJSON_AddStringToObject(body, "displayName", args.name);
        if (args.token[0] != '\0')
            cJSON_AddStringToObject(body, "token", args.token);
        char *raw = cJSON_PrintUnformatted(body);
        cJSON_Delete(body);
        char *resp = NULL;
        const bool ok = raw != NULL &&
                        ms_signaling_request(sig, "join", raw, &resp, err,
                                             sizeof(err), 15000);
        free(raw);
        if (!ok) {
            fprintf(stderr, "join failed: %s\n", err);
            ms_signaling_destroy(sig);
            xrtc_deinit();
            return 3;
        }
        (void)json_get_string(resp, "peerId", self_peer_id,
                              sizeof(self_peer_id));
        free(resp);
        printf("[client] joined room=%s peerId=%s\n", args.room,
               self_peer_id);
    }

    // ---- 发布（pub/both）----
    char *pub_resp = NULL;
    if (want_pub) {
        MsPublisherOpts popt;
        memset(&popt, 0, sizeof(popt));
        popt.send_video = args.send_video;
        popt.send_audio = args.send_audio;
        popt.input_file = args.input_file[0] != '\0' ? args.input_file : NULL;
        pub = ms_publisher_create(&popt);
        if (pub == NULL) {
            exit_code = 4;
            goto run;
        }
        // offer 缓冲：SDP ~2-4KB，留足余量。
        char *offer = (char *)malloc(16384);
        if (offer == NULL ||
            !ms_publisher_create_offer(pub, offer, 16384)) {
            fprintf(stderr, "create offer failed\n");
            free(offer);
            exit_code = 4;
            goto run;
        }
        printf("[client] offer created (%zu bytes)\n", strlen(offer));
        if (getenv("XRTC_DEBUG_SDP") != NULL)
            fprintf(stderr, "[debug] offer sdp:\n%s\n", offer);

        cJSON *body = cJSON_CreateObject();
        cJSON_AddStringToObject(body, "sdpOffer", offer);
        // 虚拟源（640x480）上报视频档位标签。
        if (args.send_video && args.input_file[0] == '\0') {
            cJSON *layers = cJSON_CreateArray();
            cJSON_AddItemToArray(layers, cJSON_CreateString("480p"));
            cJSON_AddItemToObject(body, "videoLayers", layers);
        }
        char *raw = cJSON_PrintUnformatted(body);
        cJSON_Delete(body);
        free(offer);
        const bool ok =
            raw != NULL && ms_signaling_request(sig, "publish", raw,
                                                &pub_resp, err, sizeof(err),
                                                30000);
        free(raw);
        if (!ok) {
            fprintf(stderr, "publish failed: %s\n", err);
            exit_code = 5;
            goto run;
        }
        char answer[32768];
        if (!json_get_string(pub_resp, "sdpAnswer", answer,
                             sizeof(answer))) {
            fprintf(stderr, "publish response missing sdpAnswer\n");
            exit_code = 6;
            goto run;
        }
        printf("[client] got answer (%zu bytes)\n", strlen(answer));
        if (getenv("XRTC_DEBUG_SDP") != NULL)
            fprintf(stderr, "[debug] answer sdp:\n%s\n", answer);
        if (!ms_publisher_set_answer(pub, answer)) {
            fprintf(stderr, "set answer failed\n");
            exit_code = 7;
            goto run;
        }
        // 保存 producerId，退出时主动调用 closeProducer 回收。
        {
            cJSON *d = cJSON_Parse(pub_resp);
            const cJSON *producers =
                d != NULL
                    ? cJSON_GetObjectItemCaseSensitive(d, "producers")
                    : NULL;
            if (cJSON_IsArray(producers)) {
                const cJSON *p = NULL;
                cJSON_ArrayForEach(p, producers) {
                    const cJSON *id =
                        cJSON_GetObjectItemCaseSensitive(p, "id");
                    if (cJSON_IsString(id) &&
                        producer_count < MAX_PRODUCERS) {
                        copy_arg(producer_ids[producer_count], STR_LEN,
                                 id->valuestring);
                        ++producer_count;
                        printf("[client] producer id=%s\n",
                               id->valuestring);
                    }
                }
            }
            cJSON_Delete(d);
            if (producer_count == 0)
                fprintf(stderr,
                        "[client] WARN: publish response has no producers\n");
        }
        if (!ms_publisher_start_capture(pub)) {
            fprintf(stderr, "start capture failed\n");
            exit_code = 8;
            goto run;
        }
        printf("[client] publishing%s...\n",
               args.input_file[0] != '\0' ? " (file source)" : "");
    }

    // ---- 订阅（sub/both）----
    if (want_sub) {
        MsSubscriberOpts sopt;
        memset(&sopt, 0, sizeof(sopt));
        sopt.self_peer_id = self_peer_id;
        sopt.self_name = args.name;
        sub = ms_subscriber_create(sig, &sopt);
        if (sub == NULL) {
            exit_code = 9;
            goto run;
        }
        for (uint32_t i = 0; i < args.watch_count; ++i)
            (void)ms_subscriber_watch(sub, args.watch[i]);
        if (!ms_subscriber_start(sub, err, sizeof(err))) {
            fprintf(stderr, "subscriber start failed: %s\n", err);
            ms_subscriber_destroy(sub);
            sub = NULL;
            exit_code = 9;
            goto run;
        }
    }

run:
    if (exit_code == 0) {
        // 发布侧等待连通（最多 20s，超时不阻断，仅告警）。
        if (pub != NULL) {
            const uint64_t deadline = xrtc_plat_time_ms() + 20000;
            while (!g_stop && xrtc_plat_time_ms() < deadline) {
                if (ms_publisher_state(pub) == XRTC_PC_CONNECTED)
                    break;
                xrtc_plat_sleep_ms(200);
            }
            if (ms_publisher_state(pub) == XRTC_PC_CONNECTED)
                printf("[client] peer connected, media flowing\n");
            else
                fprintf(stderr,
                        "[client] WARN: not connected within 20s (state=%d)\n",
                        (int)ms_publisher_state(pub));
        }

        const uint64_t run_start = xrtc_plat_time_ms();
        uint64_t last_stats = run_start;
        while (!g_stop) {
            xrtc_plat_sleep_ms(200);
            const uint64_t now = xrtc_plat_time_ms();
            if (now - last_stats >= 5000) {
                last_stats = now;
                if (pub != NULL) {
                    uint64_t pkts, bytes;
                    ms_publisher_send_stats(pub, &pkts, &bytes);
                    printf("[pub] state=%d packets=%llu bytes=%llu\n",
                           (int)ms_publisher_state(pub),
                           (unsigned long long)pkts,
                           (unsigned long long)bytes);
                }
                if (sub != NULL)
                    ms_subscriber_print_stats(sub);
                fflush(stdout);
            }
            if (args.duration_sec > 0 &&
                now - run_start >= (uint64_t)args.duration_sec * 1000) {
                printf("[client] duration %ds reached, stopping\n",
                       args.duration_sec);
                break;
            }
        }
    }

    // 退出顺序：先停订阅，再停发布（采集→closeProducer→PC），最后关信令。
    g_stop = 1;
    uint64_t sub_frames = 0;
    if (sub != NULL) {
        sub_frames = ms_subscriber_total_frames(sub);
        printf("[sub] total frames received=%llu\n",
               (unsigned long long)sub_frames);
        ms_subscriber_destroy(sub);
    }
    uint64_t pub_pkts = 0;
    if (pub != NULL) {
        ms_publisher_stop_capture(pub);
        ms_publisher_send_stats(pub, &pub_pkts, &(uint64_t){0});
        printf("[client] final stats packets=%llu\n",
               (unsigned long long)pub_pkts);
        for (uint32_t i = 0; i < producer_count; ++i) {
            char close_data[128];
            snprintf(close_data, sizeof(close_data),
                     "{\"producerId\":\"%s\"}", producer_ids[i]);
            char *resp = NULL;
            if (ms_signaling_request(sig, "closeProducer", close_data, &resp,
                                     err, sizeof(err), 10000)) {
                printf("[client] closed producer id=%s\n", producer_ids[i]);
            } else {
                fprintf(stderr, "[client] closeProducer failed for %s: %s\n",
                        producer_ids[i], err);
            }
            free(resp);
        }
        ms_publisher_destroy(pub);
    }
    free(pub_resp);
    ms_signaling_destroy(sig);
    xrtc_deinit();

    // --duration 断言（退出码 10）：pub/both 须发出媒体包；纯 sub 须收到媒体帧。
    if (exit_code == 0 && args.duration_sec > 0) {
        if (want_pub && pub_pkts == 0) {
            fprintf(stderr, "[client] ASSERT FAIL: no media packets sent\n");
            exit_code = 10;
        } else if (strcmp(args.role, "sub") == 0 && sub_frames == 0) {
            fprintf(stderr, "[sub] ASSERT FAIL: no frames received\n");
            exit_code = 10;
        }
    }
    printf("[client] exited code=%d\n", exit_code);
    return exit_code;
}
