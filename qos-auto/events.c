/* Append complete events to a private per-run log. No network work on the test path. */
#include "qos.h"
#include <stdio.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
void publish(const char *kind, const cJSON *data, int stage)
{
    const char *path = getenv("QOS_EVENTS");
    if (!path) return;
    /* Interval and echo events originate in different threads. */
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&lock);
    static FILE *out;
    if (!out && !(out = fopen(path,"a"))) die("cannot open live event file");
    char *json = cJSON_PrintUnformatted(data);
    if (!json) die("cannot format event");
    if (fprintf(out,"{\"type\":\"%s\",\"stage\":%d,\"data\":%s}\n", kind, stage, json)<0 ||
        fflush(out)) die("cannot write live event");
    cJSON_free(json);
    pthread_mutex_unlock(&lock);
}
void interval_event(struct iperf_test *test, char *text)
{
    (void)test;
    if (!getenv("QOS_EVENTS")) return;
    cJSON *event = cJSON_Parse(text);
    const char *name = cJSON_GetStringValue(cJSON_GetObjectItem(event,"event"));
    if (name && !strcmp(name,"interval")) {
        cJSON *sum = cJSON_GetObjectItem(cJSON_GetObjectItem(event,"data"),"sum");
        if (sum) publish("interval", sum, 0);
    }
    cJSON_Delete(event);
}

/* Keep the v1 plan unchanged. The terminal viewer can replay the search
 * from profile metadata without access to the original event log. */
void attach_history(cJSON *result)
{
    const char *path = getenv("QOS_EVENTS");
    if (!path) return;
    FILE *in = fopen(path, "r");
    if (!in) die("cannot read live event file");
    cJSON *history = cJSON_CreateArray();
    char *line = NULL;
    size_t cap = 0;
    while (getline(&line, &cap, in) >= 0) {
        cJSON *event = cJSON_Parse(line);
        const char *type = cJSON_GetStringValue(cJSON_GetObjectItem(event, "type"));
        int done = type && (!strcmp(type, "plan") || !strcmp(type, "profile"));
        if (type && !strcmp(type, "candidate"))
            cJSON_AddItemToArray(history, cJSON_DetachItemFromObject(event, "data"));
        cJSON_Delete(event);
        if (done) break;
    }
    free(line);
    fclose(in);
    if (cJSON_GetArraySize(history)) cJSON_AddItemToObject(result, "search_history", history);
    else cJSON_Delete(history);
}
