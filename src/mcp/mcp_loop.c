/* The event loop of the server: one thread reads, the caller's thread answers one request after the other. So a client
 * can cancel a request while it runs or waits, a ping gets its answer at once, and the end of the input is seen. */
#include "mcp/mcp.h"
#include "mcp/mcp_internal.h"

#include "foundation/compat.h"
#include "foundation/compat_thread.h"
#include "foundation/log.h"

#include <fcntl.h>
#include <io.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>

enum {
    LEFT_MS = 1000, /* a client that has closed the input gets what is ready by then */
    END_MS = 3000,  /* that long the cancelled work may take to notice it */
    BUSY_MS = 200   /* a ping waits for its turn that long */
};

typedef struct message {
    struct message *next;
    char *text;
    bool framed;    /* with Content-Length, as the answer will be */
    bool cancelled; /* nobody waits for the answer */
    bool parsed;
    cbm_jsonrpc_request_t request; /* if `parsed` */
} message_t;

typedef struct {
    cbm_mcp_server_t *srv;
    FILE *in, *out;
    SRWLOCK output;
    SRWLOCK lock; /* of the rest */
    CONDITION_VARIABLE changed;
    message_t *first, **end; /* waiting */
    message_t *active;
    ULONGLONG active_since;
    bool closed; /* nothing more will come */
} loop_t;

static void free_message(message_t *m) {
    if (m->parsed) {
        cbm_jsonrpc_request_free(&m->request);
    }
    free(m->text);
    free(m);
}

static void send_text(loop_t *l, const char *text, bool framed) {
    AcquireSRWLockExclusive(&l->output);
    if (framed) {
        (void)fprintf(l->out, "Content-Length: %zu\r\n\r\n%s", strlen(text), text);
    } else {
        (void)fprintf(l->out, "%s\n", text);
    }
    (void)fflush(l->out);
    ReleaseSRWLockExclusive(&l->output);
}

/* ---- the reading thread ---- */

static bool is_meant(const message_t *m, const char *params) {
    return m->parsed && m->request.has_id && cbm_mcp_cancel_request_matches(params, m->request.id, m->request.id_str);
}

static void cancel(loop_t *l, const char *params) {
    AcquireSRWLockExclusive(&l->lock);
    if (l->active && is_meant(l->active, params)) {
        l->active->cancelled = true;
        (void)cbm_mcp_server_cancel_active(l->srv);
        cbm_log_info("mcp.cancelled", "request", "running");
    }
    for (message_t *m = l->first; m; m = m->next) {
        m->cancelled |= is_meant(m, params);
    }
    ReleaseSRWLockExclusive(&l->lock);
}

/* Is a long request in the way of the others? */
static bool is_busy(loop_t *l) {
    AcquireSRWLockShared(&l->lock);
    bool busy = l->active && GetTickCount64() - l->active_since > BUSY_MS;
    ReleaseSRWLockShared(&l->lock);
    return busy;
}

/* True if the message needs no turn. */
static bool take_at_once(loop_t *l, const message_t *m) {
    const char *method = m->parsed ? m->request.method : NULL;
    if (method && !m->request.has_id && strcmp(method, "notifications/cancelled") == 0) {
        cancel(l, m->request.params_raw);
        return true;
    }
    if (!method || !m->request.has_id || strcmp(method, "ping") != 0 || !is_busy(l)) {
        return false;
    }
    cbm_jsonrpc_response_t response = {.id = m->request.id, .id_str = m->request.id_str, .result_json = "{}"};
    char *text = cbm_jsonrpc_format_response(&response);
    if (text) {
        send_text(l, text, m->framed);
    }
    free(text);
    return true;
}

static void add_message(loop_t *l, message_t *m) {
    AcquireSRWLockExclusive(&l->lock);
    *l->end = m;
    l->end = &m->next;
    ReleaseSRWLockExclusive(&l->lock);
    WakeAllConditionVariable(&l->changed);
}

/* And not a file as input? */
static bool has_client(const loop_t *l) {
    return GetFileType((HANDLE)_get_osfhandle(cbm_fileno(l->in))) != FILE_TYPE_DISK;
}

/* With the lock held. True if all is answered. */
static bool wait_for_end(loop_t *l, int ms) {
    ULONGLONG end = GetTickCount64() + (ULONGLONG)ms;
    for (ULONGLONG now; (l->first || l->active) && (now = GetTickCount64()) < end;) {
        SleepConditionVariableSRW(&l->changed, &l->lock, (DWORD)(end - now), 0);
    }
    return !l->first && !l->active;
}

/* The client has gone, or it waits for this process to end: nobody needs a long answer any more. A file as input only
 * says that this were all requests. */
static void close_queue(loop_t *l) {
    bool client = has_client(l);
    AcquireSRWLockExclusive(&l->lock);
    l->closed = true;
    WakeAllConditionVariable(&l->changed);
    if (client && !wait_for_end(l, LEFT_MS)) {
        for (message_t *m = l->first; m; m = m->next) {
            m->cancelled = true;
        }
        if (l->active) {
            l->active->cancelled = true;
            (void)cbm_mcp_server_cancel_active(l->srv);
        }
        cbm_log_info("mcp.cancelled", "request", "the input was closed");
        if (!wait_for_end(l, END_MS)) {
            /* Nothing is lost: an index gets its name when it is complete, and workers end with this process. */
            cbm_log_warn("mcp.exit", "reason", "the running request did not end");
            _exit(0);
        }
    }
    ReleaseSRWLockExclusive(&l->lock);
}

static void *read_messages(void *context) {
    loop_t *l = context;
    char *text = NULL;
    bool framed = false;
    while (cbm_mcp_read_message(l->in, &text, &framed) > 0) {
        message_t *m = calloc(1, sizeof(*m));
        if (!m) {
            free(text);
            break;
        }
        *m = (message_t){.text = text, .framed = framed};
        m->parsed = cbm_jsonrpc_parse(text, &m->request) >= 0;
        if (take_at_once(l, m)) {
            free_message(m);
        } else {
            add_message(l, m);
        }
    }
    close_queue(l);
    return NULL;
}

/* ---- the answering thread ---- */

/* The next message, now the active one; NULL at the end. */
static message_t *next_message(loop_t *l) {
    AcquireSRWLockExclusive(&l->lock);
    message_t *m = NULL;
    for (;;) {
        while (!l->first && !l->closed) {
            SleepConditionVariableSRW(&l->changed, &l->lock, INFINITE, 0);
        }
        m = l->first;
        if (!m) {
            break;
        }
        l->first = m->next;
        l->end = l->first ? l->end : &l->first;
        if (!m->cancelled) {
            break;
        }
        free_message(m);
    }
    if (m) {
        /* Opened here, so that a cancellation from now on is not lost. */
        (void)cbm_mcp_server_request_scope_begin(l->srv);
        l->active = m;
        l->active_since = GetTickCount64();
    }
    ReleaseSRWLockExclusive(&l->lock);
    return m;
}

static bool end_message(loop_t *l, message_t *m) {
    AcquireSRWLockExclusive(&l->lock);
    bool wanted = !m->cancelled;
    l->active = NULL;
    cbm_mcp_server_request_scope_end(l->srv);
    ReleaseSRWLockExclusive(&l->lock);
    return wanted;
}

int cbm_mcp_server_run(cbm_mcp_server_t *srv, FILE *in, FILE *out) {
    /* Without the translation of line ends, which would spoil the byte counts of Content-Length. */
    _setmode(cbm_fileno(in), _O_BINARY);
    _setmode(cbm_fileno(out), _O_BINARY);
    loop_t l = {.srv = srv, .in = in, .out = out, .output = SRWLOCK_INIT, .lock = SRWLOCK_INIT};
    l.end = &l.first;
    InitializeConditionVariable(&l.changed);
    cbm_thread_t reader;
    if (cbm_thread_create(&reader, 0, read_messages, &l) != 0) {
        return -1;
    }
    for (message_t *m; (m = next_message(&l)) != NULL;) {
        char *answer = cbm_mcp_server_handle(srv, m->text);
        bool framed = m->framed;
        if (answer && end_message(&l, m)) { /* a cancelled request gets none: so the protocol wants it */
            send_text(&l, answer, framed);
        } else if (!answer) {
            (void)end_message(&l, m);
        }
        WakeAllConditionVariable(&l.changed);
        free(answer);
        free_message(m);
    }
    (void)cbm_thread_join(&reader);
    if (has_client(&l)) {
        cbm_mcp_server_leave_memory(srv);
    }
    return 0;
}
