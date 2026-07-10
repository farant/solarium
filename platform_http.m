/* platform_http.m — see platform_http.h. NSURLSession completions push into
   a small mutex-guarded ring; http_poll drains it on the main thread. */

#import <Foundation/Foundation.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include "platform_http.h"

#define HTTP_QUEUE_CAP 32

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static HttpResult g_queue[HTTP_QUEUE_CAP];
static int g_count = 0;
static NSURLSession *g_session = nil;

void http_init(void) {
    if (g_session) return;
    NSURLSessionConfiguration *cfg = [NSURLSessionConfiguration ephemeralSessionConfiguration];
    cfg.timeoutIntervalForRequest = 15.0;
    g_session = [NSURLSession sessionWithConfiguration:cfg];
}

static void push_result(int rid, int status, NSData *data) {
    pthread_mutex_lock(&g_lock);
    if (g_count < HTTP_QUEUE_CAP) {
        HttpResult *r = &g_queue[g_count++];
        r->id = rid;
        r->status = status;
        r->body_len = data ? (long)data.length : 0;
        r->body = (char *)malloc((size_t)r->body_len + 1);
        if (r->body) {
            if (data && r->body_len > 0) memcpy(r->body, data.bytes, (size_t)r->body_len);
            r->body[r->body_len] = 0;
        } else {
            /* OOM: deliver an empty (non-NULL) body so the "never NULL" contract
               holds; if even 1 byte is unavailable, drop the slot entirely */
            r->body = (char *)malloc(1);
            if (r->body) {
                r->body[0] = 0;
                r->body_len = 0;
            } else {
                g_count--;   /* roll back the enqueue; nothing usable to deliver */
            }
        }
    }
    pthread_mutex_unlock(&g_lock);
}

void http_request(int rid, const char *url, const char *bearer,
                  const char *json_body) {
    NSURL *u;
    NSMutableURLRequest *req;
    if (!g_session) http_init();
    u = [NSURL URLWithString:[NSString stringWithUTF8String:url]];
    if (!u) { push_result(rid, 0, nil); return; }
    req = [NSMutableURLRequest requestWithURL:u];
    if (bearer) {
        [req setValue:[NSString stringWithFormat:@"Bearer %s", bearer]
             forHTTPHeaderField:@"Authorization"];
    }
    if (json_body) {
        req.HTTPMethod = @"POST";
        [req setValue:@"application/json" forHTTPHeaderField:@"Content-Type"];
        req.HTTPBody = [NSData dataWithBytes:json_body length:strlen(json_body)];
    }
    [[g_session dataTaskWithRequest:req
                  completionHandler:^(NSData *data, NSURLResponse *resp, NSError *err) {
        int status = 0;
        if (!err && [resp isKindOfClass:[NSHTTPURLResponse class]])
            status = (int)((NSHTTPURLResponse *)resp).statusCode;
        push_result(rid, status, err ? nil : data);
    }] resume];
}

int http_poll(HttpResult *out, int max) {
    int n;
    pthread_mutex_lock(&g_lock);
    n = g_count < max ? g_count : max;
    if (n > 0) {
        memcpy(out, g_queue, (size_t)n * sizeof(HttpResult));
        memmove(g_queue, g_queue + n, (size_t)(g_count - n) * sizeof(HttpResult));
        g_count -= n;
    }
    pthread_mutex_unlock(&g_lock);
    return n;
}

int http_poll_range(HttpResult *out, int max, int id_lo, int id_hi) {
    int taken = 0;
    int kept  = 0;
    int i;
    HttpResult tmp[HTTP_QUEUE_CAP];
    pthread_mutex_lock(&g_lock);
    for (i = 0; i < g_count; i++) {
        if (taken < max && g_queue[i].id >= id_lo && g_queue[i].id <= id_hi) {
            out[taken++] = g_queue[i];
        } else {
            tmp[kept++]  = g_queue[i];
        }
    }
    if (taken > 0) {
        memcpy(g_queue, tmp, (size_t)kept * sizeof(HttpResult));
        g_count = kept;
    }
    pthread_mutex_unlock(&g_lock);
    return taken;
}
