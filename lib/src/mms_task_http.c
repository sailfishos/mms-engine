/*
 * Copyright (C) 2026 Jolla Mobile Ltd
 * Copyright (C) 2013-2020 Jolla Ltd.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 2 as
 * published by the Free Software Foundation.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 */

#define GLIB_DISABLE_DEPRECATION_WARNINGS
#define GLOG_MODULE_NAME MMS_TASK_HTTP_LOG

#include "mms_task_http.h"

#include "mms_addr.h"
#include "mms_connection.h"
#include "mms_file_util.h"
#include "mms_lib_log.h"
#include "mms_mtu.h"
#include "mms_null_output_stream.h"
#include "mms_resolver.h"
#include "mms_route.h"
#include "mms_settings.h"
#include "mms_transfer_list.h"

#include <gutil_log.h>
#include <gutil_misc.h>

#include <ctype.h>
#include <sys/ioctl.h>
#include <arpa/inet.h>
#include <net/if.h>

#include <gio/gunixoutputstream.h>

GLOG_MODULE_DEFINE2("mms-task-http", MMS_TASK_LOG);

#define MAX_MMS_MTU 1280

/* Appeared in libsoup somewhere between 2.41.5 and 2.41.90 */
#ifndef SOUP_SESSION_LOCAL_ADDRESS
#  define SOUP_SESSION_LOCAL_ADDRESS "local-address"
#endif

#if SOUP_CHECK_VERSION(2,42,0)
#  define soup_session_async_new_with_options soup_session_new_with_options
#  define soup_session_async_new soup_session_new
#endif

#if SOUP_MAJOR_VERSION >= 3

typedef GUri MmsHttpUri;
typedef GSocketAddress MmsSocketAddress;

#define SOUP_SESSION_REMOTE_CONNECTABLE "remote-connectable"

#define mms_http_uri_new(uri) g_uri_parse(uri, SOUP_HTTP_URI_FLAGS, NULL)
#define mms_http_uri_to_string(uri) g_uri_to_string(uri)
#define mms_http_uri_get_host(uri) g_uri_get_host(uri)
#define mms_http_uri_get_port(uri) g_uri_get_port(uri)
static void mms_http_uri_free(GUri* uri) { if (uri) g_uri_unref(uri); }
static GUri* mms_http_uri_set_host(GUri* uri, const gchar* host)
{
    GUri* ret = g_uri_build(g_uri_get_flags(uri), g_uri_get_scheme(uri),
        g_uri_get_userinfo(uri), host, g_uri_get_port(uri),
        g_uri_get_path(uri), g_uri_get_query(uri), g_uri_get_fragment(uri));

    g_uri_unref(uri);
    return ret;
}
#define mms_socket_address_new_from_sockaddr(sa,len) \
    g_socket_address_new_from_native(sa,len)

#define SOUP_SESSION_USER_AGENT "user-agent"

#else /* SOUP_MAJOR_VERSION < 3 */

typedef SoupURI MmsHttpUri;
typedef SoupAddress MmsSocketAddress;

#define mms_http_uri_new(uri) soup_uri_new(uri)
#define mms_http_uri_to_string(uri) soup_uri_to_string(uri, FALSE)
#define mms_http_uri_get_host(uri) soup_uri_get_host(uri)
#define mms_http_uri_get_port(uri) soup_uri_get_port(uri)
#define mms_http_uri_set_host(uri,host) (soup_uri_set_host(uri,host), uri)
static void mms_http_uri_free(SoupURI* uri) { if (uri) soup_uri_free(uri); }
#define mms_socket_address_new_from_sockaddr(sa,len) \
    soup_address_new_from_sockaddr(sa,len)
#define soup_message_get_request_headers(msg) ((msg)->request_headers)
#define soup_message_get_response_headers(msg) ((msg)->response_headers)

#endif /* SOUP_MAJOR_VERSION < 3 */

/* HTTP task state */
typedef enum _mms_http_state {
    MMS_HTTP_READY,         /* Ready to run */
    MMS_HTTP_ACTIVE,        /* Sending or receiving the data */
    MMS_HTTP_PAUSED,        /* Sleeping or waiting for connection */
    MMS_HTTP_DONE           /* HTTP transaction has been finished */
} MMS_HTTP_STATE;

#define MMS_HTTP_MAX_CHUNK (4046)

/* Soup message signals */
enum mms_http_soup_message_signals {
#if SOUP_MAJOR_VERSION >= 3
    MMS_SOUP_MESSAGE_SIGNAL_WROTE_BODY_DATA,
    MMS_SOUP_MESSAGE_SIGNAL_GOT_BODY_DATA,
#else /* libsoup 2.x */
    MMS_SOUP_MESSAGE_SIGNAL_WROTE_HEADERS,
    MMS_SOUP_MESSAGE_SIGNAL_WROTE_CHUNK,
    MMS_SOUP_MESSAGE_SIGNAL_GOT_CHUNK,
#endif
    MMS_SOUP_MESSAGE_SIGNAL_GOT_HEADERS,
    MMS_SOUP_MESSAGE_SIGNAL_COUNT
};

/* Transfer context */
typedef struct mms_http_transfer {
    MMSConnection* connection;
    MMSAddr* netif_addr;
    MMSRoute* mmsc_route;
    MMSRoute** dns_routes;
    MMSMtu* mtu_limit;
    MmsHttpUri* proxy_uri;
    SoupSession* session;
    SoupMessage* message;
    GBytes* send_data;
    GOutputStream* receive_stream;
    guint resolve_id;
    gsize bytes_sent;
    gsize bytes_received;
    gsize bytes_to_receive;
    gulong msg_signal_id[MMS_SOUP_MESSAGE_SIGNAL_COUNT];
} MMSHttpTransfer;

/* Private state */
struct mms_task_http_priv {
    MMSHttpTransfer* tx;
    char* uri;
    char* send_path;
    char* receive_path;
    char* receive_file;
    char* transfer_type;
    MMS_HTTP_STATE transaction_state;
    MMS_CONNECTION_TYPE connection_type;
};

#define PARENT_CLASS mms_task_http_parent_class
#define THIS_TYPE mms_task_http_get_type()
#define THIS(obj) G_TYPE_CHECK_INSTANCE_CAST(obj, THIS_TYPE, MMSTaskHttp)
#define GET_THIS_CLASS(obj) G_TYPE_INSTANCE_GET_CLASS(obj, \
        THIS_TYPE, MMSTaskHttpClass)

G_DEFINE_TYPE(MMSTaskHttp, mms_task_http, MMS_TYPE_TASK)

static
MmsHttpUri*
mms_http_uri_parse(
    const char* raw_uri)
{
    MmsHttpUri* uri = NULL;

    if (raw_uri) {
        static const char* http = "http://";
        const char* uri_to_parse;
        char* tmp_uri = NULL;

        if (g_str_has_prefix(raw_uri, http)) {
            uri_to_parse = raw_uri;
        } else {
            uri_to_parse = tmp_uri = g_strconcat(http, raw_uri, NULL);
        }
        uri = mms_http_uri_new(uri_to_parse);
        if (!uri) {
            GERR("Could not parse %s as a URI", uri_to_parse);
        }
        g_free(tmp_uri);
    }
    return uri;
}

static
void
mms_http_set_proxy_uri(
    SoupSession* session,
    MmsHttpUri* proxy_uri)
{
#if SOUP_MAJOR_VERSION >= 3
    char* uri = mms_http_uri_to_string(proxy_uri);
    GProxyResolver* resolver = g_simple_proxy_resolver_new(uri, NULL);

    soup_session_set_proxy_resolver(session, resolver);
    g_object_unref(resolver);
    g_free(uri);
#else
    g_object_set(session, SOUP_SESSION_PROXY_URI, proxy_uri, NULL);
#endif
}

static
MmsHttpUri*
mms_http_proxy_uri(
    MMSConnection* conn)
{
    if (conn->mmsproxy && conn->mmsproxy[0]) {
        MmsHttpUri* proxy_uri = mms_http_uri_parse(conn->mmsproxy);

        if (proxy_uri) {
            const char* proxy_host = mms_http_uri_get_host(proxy_uri);

            GDEBUG("MMS proxy %s", conn->mmsproxy);
            if (proxy_host[0] == '0' || strstr(proxy_host, ".0")) {
                /*
                 * Some operators provide IP address of the MMS proxy
                 * prepending zeros to each number shorter then 3 digits,
                 * e.g. "192.168.094.023" instead of "192.168.94.23".
                 * That may look nicer but it's actually wrong because
                 * the numbers starting with zeros are interpreted as
                 * octal numbers. In the example above 023 actually means
                 * 16 and 094 is not a valid number at all.
                 *
                 * In addition to publishing these broken settings on their
                 * web sites, some of the operators send them over the air,
                 * in which case we can't even blame the user for entering
                 * an invalid IP address. We better be prepared to deal with
                 * those.
                 *
                 * Since nobody in the world seems to be actually using the
                 * octal notation to write an IP address, let's remove the
                 * leading zeros if we find them in the host part of the MMS
                 * proxy URL.
                 */
                char* host;
                char** parts = g_strsplit(proxy_host, ".", -1);
                guint count = g_strv_length(parts);

                if (count == 4) {
                    char** ptr = parts;

                    while (*ptr) {
                        char* part = *ptr;

                        while (part[0] == '0' && isdigit(part[1])) {
                            memmove(part, part+1, strlen(part));
                        }
                        *ptr++ = part;
                    }
                    host = g_strjoinv(".", parts);
                    GDEBUG("MMS proxy host %s => %s", proxy_host, host);
                    proxy_uri = mms_http_uri_set_host(proxy_uri, host);
                    g_free(host);
                }
                g_strfreev(parts);
            }
            return proxy_uri;
        }
    }
    return NULL;
}

static
SoupSession*
mms_http_create_session(
    const MMSSettingsSimData* cfg,
    MMSConnection* conn,
#if SOUP_MAJOR_VERSION >= 3
    GSocketAddress* remote_address,
#endif
    MmsHttpUri* proxy_uri)
{
    SoupSession* session = NULL;
    MmsSocketAddress* local_address = NULL;

    /* Determine address of the MMS interface */
    if (conn->netif && conn->netif[0]) {
        struct ifreq ifr;
        int fd = socket(AF_INET, SOCK_DGRAM, 0);

        if (fd >= 0) {
            memset(&ifr, 0, sizeof(ifr));
            strncpy(ifr.ifr_name, conn->netif, IFNAMSIZ-1);
            if (ioctl(fd, SIOCGIFADDR, &ifr) >= 0) {
#if GUTIL_LOG_DEBUG
                if (GLOG_ENABLED(GLOG_LEVEL_DEBUG)) {
                    char buf[128];
                    int af = ifr.ifr_addr.sa_family;

                    buf[0] = 0;
                    if (af == AF_INET) {
                        struct sockaddr_in* addr = (void*)&ifr.ifr_addr;

                        inet_ntop(af, &addr->sin_addr, buf, sizeof(buf));
                    } else if (af == AF_INET6) {
                        struct sockaddr_in6* addr = (void*)&ifr.ifr_addr;

                        inet_ntop(af, &addr->sin6_addr, buf, sizeof(buf));
                    } else {
                        snprintf(buf, sizeof(buf), "<address family %d>", af);
                    }
                    buf[sizeof(buf)-1] = 0;
                    GDEBUG("MMS interface address %s", buf);
                }
#endif /* GUTIL_LOG_DEBUG */
                local_address = mms_socket_address_new_from_sockaddr
                    (&ifr.ifr_addr, sizeof(ifr.ifr_addr));
            } else {
                GERR("Failed to query IP address of %s: %s",
                    conn->netif, strerror(errno));
            }
            close(fd);
        }
    } else {
        GWARN("MMS interface is unknown");
    }

    /*
     * "local-address" and "remote-connectable" (libsoup 3.x) can only be
     * set at contruction time.
     */
#if SOUP_MAJOR_VERSION >= 3
    if (remote_address) {
        if (local_address) {
            session = soup_session_async_new_with_options(
                SOUP_SESSION_LOCAL_ADDRESS, local_address,
                SOUP_SESSION_REMOTE_CONNECTABLE, remote_address,
                NULL);
        } else {
            session = soup_session_async_new_with_options(
                SOUP_SESSION_REMOTE_CONNECTABLE, remote_address,
                NULL);
        }
    } else
#endif /* SOUP_MAJOR_VERSION >= 3 */
    if (local_address) {
        session = soup_session_async_new_with_options(
            SOUP_SESSION_LOCAL_ADDRESS, local_address,
            NULL);
    } else {
        /* No local address so bind to any interface */
        session = soup_session_async_new();
    }

    if (proxy_uri) {
        mms_http_set_proxy_uri(session, proxy_uri);
    }

    if (cfg && cfg->user_agent) {
        g_object_set(session, SOUP_SESSION_USER_AGENT, cfg->user_agent, NULL);
    }

    gutil_object_unref(local_address);
    return session;
}

static
MMSHttpTransfer*
mms_http_transfer_new(
    const MMSSettingsSimData* cfg,
    MMSConnection* connection,
    const char* method,
    const char* uri,
    GBytes* send_data,
    GOutputStream* receive_stream)
{
    MmsHttpUri* soup_uri = mms_http_uri_parse(uri);

    if (soup_uri) {
        MMSHttpTransfer* tx = g_new0(MMSHttpTransfer, 1);

        tx->proxy_uri = mms_http_proxy_uri(connection);
        tx->netif_addr = mms_addr_new(connection->netif, connection->address);
        tx->mtu_limit = mms_mtu_new(connection->netif, MAX_MMS_MTU);
        tx->message = soup_message_new_from_uri(method, soup_uri);
        tx->connection = mms_connection_ref(connection);
        if (send_data) tx->send_data = g_bytes_ref(send_data);
        gutil_object_ref(tx->receive_stream = receive_stream);
        mms_http_uri_free(soup_uri);
        soup_message_set_flags(tx->message,
            SOUP_MESSAGE_NO_REDIRECT |
            SOUP_MESSAGE_NEW_CONNECTION);
        soup_message_headers_append
            (soup_message_get_request_headers(tx->message),
                "Connection", "close");
        if (cfg->uaprof && cfg->uaprof[0]) {
            const char* uaprof_header = "x-wap-profile";

            GVERBOSE("%s %s", uaprof_header, cfg->uaprof);
            soup_message_headers_append
                (soup_message_get_request_headers(tx->message),
                    uaprof_header, cfg->uaprof);
        }
        return tx;
    }
    return NULL;
}

static
void
mms_http_transfer_free(
    MMSHttpTransfer* tx)
{
    if (tx) {
        gutil_source_remove(tx->resolve_id);
        mms_http_uri_free(tx->proxy_uri);
        mms_route_unref(tx->mmsc_route);
        mms_routes_free(tx->dns_routes);
        mms_mtu_free(tx->mtu_limit);
        gutil_disconnect_handlers(tx->message, tx->msg_signal_id,
            G_N_ELEMENTS(tx->msg_signal_id));
        if (tx->session) {
            soup_session_abort(tx->session);
            g_object_unref(tx->session);
        }
        g_object_unref(tx->message);
        mms_addr_unref(tx->netif_addr);
        mms_connection_unref(tx->connection);
        if (tx->send_data) g_bytes_unref(tx->send_data);
        gutil_object_unref(tx->receive_stream);
        g_free(tx);
    }
}

static
void
mms_task_http_send_progress(
    MMSTaskHttp* self)
{
    MMSTaskHttpPriv* priv = self->priv;
    MMSHttpTransfer* tx = priv->tx;

    if (tx && tx->send_data) {
        mms_transfer_list_transfer_send_progress(self->transfers,
            self->task.id, priv->transfer_type, tx->bytes_sent,
            g_bytes_get_size(tx->send_data));
    }
}

static
void
mms_task_http_receive_progress(
    MMSTaskHttp* self)
{
    MMSTaskHttpPriv* priv = self->priv;
    MMSHttpTransfer* tx = priv->tx;

    if (tx) {
        /* Some operators don't provide Content-Length */
        GASSERT(!tx->bytes_to_receive ||
            tx->bytes_received <= tx->bytes_to_receive);
        mms_transfer_list_transfer_receive_progress(self->transfers,
            self->task.id, priv->transfer_type, tx->bytes_received,
            tx->bytes_to_receive);
    }
}

static
void
mms_task_http_set_state(
    MMSTaskHttp* self,
    MMS_HTTP_STATE new_state,
    SoupStatus ss)
{
    MMSTaskHttpPriv* priv = self->priv;

    if (priv->transaction_state != new_state &&
        priv->transaction_state != MMS_HTTP_DONE) {
        MMSTaskHttpClass* klass = GET_THIS_CLASS(self);
        const gboolean is_active = (new_state == MMS_HTTP_ACTIVE);

        /* Notify interested parties about transfer state changes */
        if (is_active != (priv->transaction_state == MMS_HTTP_ACTIVE)) {
            if (is_active) {
                mms_transfer_list_transfer_started(self->transfers,
                    self->task.id, priv->transfer_type);
                mms_task_http_send_progress(self);
            } else {
                mms_transfer_list_transfer_finished(self->transfers,
                    self->task.id, priv->transfer_type);
            }
        }

        priv->transaction_state = new_state;
        switch (new_state) {
        case MMS_HTTP_ACTIVE:
            if (klass->fn_started) klass->fn_started(self);
            break;
        case MMS_HTTP_PAUSED:
            if (klass->fn_paused) klass->fn_paused(self);
            break;
        case MMS_HTTP_DONE:
            if (klass->fn_done) klass->fn_done(self, priv->receive_path, ss);
            break;
        case MMS_HTTP_READY:
            break;
        }
    }
}

static
void
mms_task_http_finish_transfer(
    MMSTaskHttp* self)
{
    MMSTaskHttpPriv* priv = self->priv;

    if (priv->tx) {
        mms_http_transfer_free(priv->tx);
        priv->tx = NULL;
    }
}

static
void
mms_task_http_finished(
    MMSTaskHttp* self,
    SoupStatus http_status,
    const char* http_reason,
    const char* content_type)
{
    MMSTask* task = &self->task;
    MMS_HTTP_STATE next_http_state;

#if GUTIL_LOG_DEBUG
    MMSHttpTransfer* tx = self->priv->tx;
    if (tx->bytes_received) {
        GDEBUG("HTTP status %u [%s] %" G_GSIZE_FORMAT " byte(s)",
            http_status, content_type, tx->bytes_received);
    } else if (http_reason) {
        GDEBUG("HTTP status %u (%s)", http_status, http_reason);
    } else if (http_status) {
        GDEBUG("HTTP status %u", http_status);
    } else {
        GDEBUG("HTTP error");
    }
#endif /* GUTIL_LOG_DEBUG */

    /* Will retry if this was an I/O error, otherwise we consider
     * it a permanent failure */
    if (SOUP_STATUS_IS_TRANSPORT_ERROR(http_status)) {
        if (mms_task_retry(task)) {
            next_http_state = MMS_HTTP_PAUSED;
        } else {
            next_http_state = MMS_HTTP_DONE;
        }
    } else if (SOUP_STATUS_IS_SUCCESSFUL(http_status)) {
        next_http_state = MMS_HTTP_DONE;
        mms_task_set_state(task, MMS_TASK_STATE_DONE);
    } else {
        next_http_state = MMS_HTTP_DONE;
        GWARN("HTTP error %u (%s)", http_status, http_reason);
        mms_task_set_state(task, MMS_TASK_STATE_DONE);
    }
    mms_task_http_set_state(self, next_http_state, http_status);
}

static
void
mms_task_http_got_headers(
    SoupMessage* msg,
    MMSTaskHttp* self)
{
    MMSTaskHttpPriv* priv = self->priv;
    MMSHttpTransfer* tx = priv->tx;

    GASSERT(tx && tx->message == msg);
    if (tx && tx->message == msg) {
        GASSERT(!tx->bytes_received);
        tx->bytes_to_receive = (guint) soup_message_headers_get_content_length
            (soup_message_get_response_headers(msg));
#if GUTIL_LOG_VERBOSE
        if (tx->bytes_to_receive) {
            GVERBOSE("Receiving %" G_GSIZE_FORMAT " bytes",
                tx->bytes_to_receive);
        }
#endif
        mms_task_http_receive_progress(self);
    }
}

#if SOUP_MAJOR_VERSION >= 3

static
void
mms_task_http_wrote_body_data(
    SoupMessage* msg,
    guint chunk_size,
    MMSTaskHttp* self)
{
    MMSHttpTransfer* tx = self->priv->tx;
    gsize total = g_bytes_get_size(tx->send_data);

    tx->bytes_sent = MIN(tx->bytes_sent + chunk_size, total);
    GVERBOSE("%" G_GSIZE_FORMAT " bytes sent", tx->bytes_sent);
    mms_task_http_send_progress(self);
}

static
void
mms_task_http_got_body_data(
    SoupMessage* msg,
    guint chunk_size,
    MMSTaskHttp* self)
{
    MMSTaskHttpPriv* priv = self->priv;
    MMSHttpTransfer* tx = priv->tx;

    GASSERT(tx && tx->message == msg);
    if (tx && tx->message == msg) {
        if (tx->bytes_to_receive) {
            tx->bytes_received = MIN(tx->bytes_received + chunk_size,
                tx->bytes_to_receive);
        } else {
            /* The total size if unknown */
            tx->bytes_received += chunk_size;
        }

        GVERBOSE("%" G_GSIZE_FORMAT " bytes received", tx->bytes_received);
        mms_task_http_receive_progress(self);
    }
}

static
void
mms_task_http_io_finished(
    GObject* object,
    GAsyncResult* res,
    gpointer user_data)
{
    SoupSession* session = SOUP_SESSION(object);
    MMSTaskHttp* self = THIS(user_data);
    MMSTaskHttpPriv* priv = self->priv;
    GError* error = NULL;

    soup_session_send_and_splice_finish(session, res, &error);
    if (priv->tx && priv->tx->session == session) {
        SoupMessage* msg = priv->tx->message;

        if (error) {
            GERR("%s", GERRMSG(error));
            g_error_free(error);
            mms_task_http_finished(self, SOUP_STATUS_NONE, NULL, NULL);
        } else {
            mms_task_http_finished(self, soup_message_get_status(msg),
                soup_message_get_reason_phrase(msg),
                soup_message_headers_get_content_type
                    (soup_message_get_response_headers(msg), NULL));
        }
    } else {
        GVERBOSE_("ignoring stale completion");
        g_clear_error(&error);
    }
    g_object_unref(self);
}

static
void
mms_task_http_send_receive(
    MMSTaskHttp* self)
{
    MMSHttpTransfer* tx = self->priv->tx;
    GOutputStream* null_stream = NULL;

    soup_session_send_and_splice_async(tx->session, tx->message,
        tx->receive_stream ? tx->receive_stream :
        (null_stream = mms_null_output_stream_new()),
        G_OUTPUT_STREAM_SPLICE_CLOSE_SOURCE |
        G_OUTPUT_STREAM_SPLICE_CLOSE_TARGET,
        G_PRIORITY_DEFAULT, NULL,
        mms_task_http_io_finished, g_object_ref(self));
    gutil_object_unref(null_stream);
}

static
void
mms_task_http_resolved(
    GInetAddress* ia,
    gpointer user_data)
{
    MMSTaskHttp* self = THIS(user_data);
    MMSHttpTransfer* tx = self->priv->tx;
    MmsHttpUri* uri = soup_message_get_uri(tx->message);
    GSocketAddress* sa = NULL;

    tx->resolve_id = 0;
    if (ia) {
#if GUTIL_LOG_DEBUG
        if (GLOG_ENABLED(GLOG_LEVEL_DEBUG)) {
            char* str = g_inet_address_to_string(ia);

            GDEBUG("Resolved %s -> %s", mms_http_uri_get_host(uri), str);
            g_free(str);
        }
#endif /* GUTIL_LOG_DEBUG */
        tx->mmsc_route = mms_route_new(tx->connection->netif, ia);
        sa = g_inet_socket_address_new(ia, mms_http_uri_get_port(uri));
    } else {
        GWARN("Failed to resolve %s", mms_http_uri_get_host(uri));
    }

    mms_routes_free(tx->dns_routes);
    tx->dns_routes = NULL;
    tx->session = mms_http_create_session(mms_task_sim_settings(&self->task),
        tx->connection, sa, tx->proxy_uri);
    gutil_object_unref(sa);
    mms_task_http_send_receive(self);
}

#else /* SOUP_MAJOR_VERSION < 3 */

static
void
mms_task_http_write_next_chunk(
    SoupMessage* msg,
    MMSTaskHttp* self)
{
    MMSTaskHttpPriv* priv = self->priv;
    MMSHttpTransfer* tx = priv->tx;
    gsize total = 0;
    const guchar* bytes = g_bytes_get_data(tx->send_data, &total);

#if GUTIL_LOG_VERBOSE
    if (tx->bytes_sent) {
        GVERBOSE("%" G_GSIZE_FORMAT " bytes sent", tx->bytes_sent);
    }
#endif

    if (tx->bytes_sent < total) {
        gsize nbytes = MIN(MMS_HTTP_MAX_CHUNK, total - tx->bytes_sent);
        void* chunk = g_malloc(nbytes);

        memcpy(chunk, bytes + tx->bytes_sent, nbytes);
        tx->bytes_sent += nbytes;
        soup_message_body_append_take(msg->request_body, chunk, nbytes);
        mms_task_http_send_progress(self);
    } else {
        soup_message_body_complete(msg->request_body);
    }
}

static
void
mms_task_http_got_chunk(
    SoupMessage* msg,
    SoupBuffer* buf,
    MMSTaskHttp* self)
{
    MMSTaskHttpPriv* priv = self->priv;
    MMSHttpTransfer* tx = priv->tx;

    GASSERT(tx && tx->message == msg);
    if (tx && tx->message == msg) {
        GError* error = NULL;

        tx->bytes_received += buf->length;
        GVERBOSE("%" G_GSIZE_FORMAT " bytes received", tx->bytes_received);
        if (g_output_stream_write_all(tx->receive_stream, buf->data,
            buf->length, NULL, NULL, &error)) {
            mms_task_http_receive_progress(self);
        } else {
            GERR("Write error: %s", GERRMSG(error));
            g_error_free(error);
            mms_task_http_finish_transfer(self);
            mms_task_http_set_state(self, MMS_HTTP_PAUSED, 0);
            mms_task_set_state(&self->task, MMS_TASK_STATE_SLEEP);
        }
    }
}

static
void
mms_task_http_io_finished(
    SoupSession* session,
    SoupMessage* msg,
    gpointer user_data)
{
    MMSTaskHttp* self = THIS(user_data);
    MMSTaskHttpPriv* priv = self->priv;

    if (priv->tx && priv->tx->session == session) {
        mms_task_http_finished(self, msg->status_code,
            soup_status_get_phrase(msg->status_code),
            soup_message_headers_get_content_type(msg->response_headers, NULL));
    } else {
        GVERBOSE_("ignoring stale completion message");
    }
    g_object_unref(self);
}

#endif /* SOUP_MAJOR_VERSION < 3 */

static
gboolean
mms_task_http_start(
    MMSTaskHttp* self,
    MMSConnection* connection)
{
    GBytes* send_data = NULL;
    GOutputStream* receive_stream = NULL;
    MMSTaskHttpPriv* priv = self->priv;
    gboolean ok = FALSE;

    GASSERT(mms_connection_is_open(connection));
    mms_task_http_finish_transfer(self);

    /* Open the files */
    if (priv->send_path) {
        GError* error = NULL;
        GMappedFile* map = g_mapped_file_new(priv->send_path, FALSE, &error);

        if (map) {
            send_data = g_mapped_file_get_bytes(map);
            g_mapped_file_unref(map);
        } else {
            GERR("Can't map %s: %s", priv->send_path, GERRMSG(error));
            g_error_free(error);
        }
    }

    if (priv->receive_file) {
        char* dir = mms_task_dir(&self->task);
        int fd;

        if (priv->receive_path) {
            unlink(priv->receive_path);
            g_free(priv->receive_path);
            priv->receive_path = NULL;
        }
        fd = mms_create_file(dir, priv->receive_file,
            &priv->receive_path, NULL);
        if (fd >= 0) {
            receive_stream = g_unix_output_stream_new(fd, TRUE);
        }
        g_free(dir);
    }

    if ((!priv->send_path || send_data) &&
        (!priv->receive_path || receive_stream) &&
        (send_data || receive_stream)) {

        /* Set up the transfer */
        const char* uri = priv->uri ? priv->uri : connection->mmsc;
        const MMSSettingsSimData* cfg = mms_task_sim_settings(&self->task);

        priv->tx = mms_http_transfer_new(cfg, connection,
            priv->send_path ? SOUP_METHOD_POST : SOUP_METHOD_GET,
            uri, send_data, receive_stream);
        if (priv->tx) {
            MMSHttpTransfer* tx = priv->tx;
            SoupMessage* msg = tx->message;

            /* If we have data to send */
            if (priv->send_path) {
#if SOUP_MAJOR_VERSION >= 3
                soup_message_set_request_body_from_bytes(msg,
                    MMS_CONTENT_TYPE, send_data);

                /* Connect the signals */
                tx->msg_signal_id[MMS_SOUP_MESSAGE_SIGNAL_WROTE_BODY_DATA] =
                    g_signal_connect(msg, "wrote-body-data",
                    G_CALLBACK(mms_task_http_wrote_body_data), self);

#else /* SOUP_MAJOR_VERSION < 3 */

                soup_message_headers_set_content_type(
                    soup_message_get_request_headers(msg),
                    MMS_CONTENT_TYPE, NULL);
                soup_message_headers_set_content_length(
                    soup_message_get_request_headers(msg),
                    g_bytes_get_size(send_data));

                /* Connect the signals */
                tx->msg_signal_id[MMS_SOUP_MESSAGE_SIGNAL_WROTE_HEADERS] =
                    g_signal_connect(msg, "wrote-headers",
                    G_CALLBACK(mms_task_http_write_next_chunk), self);
                tx->msg_signal_id[MMS_SOUP_MESSAGE_SIGNAL_WROTE_CHUNK] =
                    g_signal_connect(msg, "wrote-chunk",
                    G_CALLBACK(mms_task_http_write_next_chunk), self);
#endif /* SOUP_MAJOR_VERSION < 3 */
            }

            /* If we expect to receive data */
            if (priv->receive_path) {
#if SOUP_MAJOR_VERSION >= 3
                tx->msg_signal_id[MMS_SOUP_MESSAGE_SIGNAL_GOT_BODY_DATA] =
                    g_signal_connect(msg, "got-body-data",
                    G_CALLBACK(mms_task_http_got_body_data), self);
#else /* SOUP_MAJOR_VERSION < 3 */
                soup_message_body_set_accumulate(msg->response_body, FALSE);

                tx->msg_signal_id[MMS_SOUP_MESSAGE_SIGNAL_GOT_CHUNK] =
                    g_signal_connect(msg, "got-chunk",
                    G_CALLBACK(mms_task_http_got_chunk), self);
#endif /* SOUP_MAJOR_VERSION < 3 */

                tx->msg_signal_id[MMS_SOUP_MESSAGE_SIGNAL_GOT_HEADERS] =
                    g_signal_connect(msg, "got-headers",
                    G_CALLBACK(mms_task_http_got_headers), self);
            }

            /* Start the transfer */
#if GUTIL_LOG_DEBUG
            if (priv->send_path) {
                const gsize bytes_to_send = g_bytes_get_size(send_data);

                if (priv->receive_path) {
                    GDEBUG("%s (%" G_GSIZE_FORMAT " bytes) -> %s -> %s",
                        priv->send_path, bytes_to_send, uri,
                        priv->receive_path);
                } else {
                    GDEBUG("%s (%" G_GSIZE_FORMAT " bytes) -> %s",
                        priv->send_path, bytes_to_send, uri);
                }
            } else {
                GDEBUG("%s -> %s", uri, priv->receive_path);
            }
#endif /* GUTIL_LOG_DEBUG */

            mms_task_http_set_state(self, MMS_HTTP_ACTIVE, 0);

#if SOUP_MAJOR_VERSION >= 3
            if (!tx->proxy_uri && connection->dns && connection->dns[0]) {
                const char* host =
                    mms_http_uri_get_host(soup_message_get_uri(tx->message));

                /* Resolve the address first */
                GDEBUG("Resolving %s", host);
                tx->dns_routes = mms_routes_new(connection->netif,
                    connection->dns);
                tx->resolve_id = mms_resolver_resolve(host,
                    connection->dns, mms_task_http_resolved, self);
            }
            /* The host can be resolved synchronously */
            if (!tx->resolve_id && !tx->session) {
                tx->session = mms_http_create_session(cfg, connection, NULL,
                    tx->proxy_uri);
                mms_task_http_send_receive(self);
            }
#else  /* SOUP_MAJOR_VERSION < 3 */
            /* Soup message queue will unref the message when it's finished
             * with it, so we need to add one more reference if we need to
             * keep the message pointer too. */
            g_object_ref(tx->message);
            tx->session = mms_http_create_session(cfg, connection,
                tx->proxy_uri);
            soup_session_queue_message(tx->session, tx->message,
                mms_task_http_io_finished, g_object_ref(self));
#endif /* SOUP_MAJOR_VERSION < 3 */
            ok = TRUE;
        }
    }
    gutil_object_unref(receive_stream);
    if (send_data) g_bytes_unref(send_data);
    return ok;
}

static
void
mms_task_http_transmit(
    MMSTask* task,
    MMSConnection* conn)
{
    if (task->state != MMS_TASK_STATE_TRANSMITTING) {
        MMSTaskHttp* self = THIS(task);

        if (mms_task_http_start(self, conn)) {
            mms_task_set_state(task, MMS_TASK_STATE_TRANSMITTING);
        } else {
            MMSTaskHttpClass* klass = GET_THIS_CLASS(task);

            if (klass->fn_done) {
                klass->fn_done(self, NULL, SOUP_STATUS_NONE);
            }
            mms_task_set_state(task, MMS_TASK_STATE_DONE);
        }
    }
}

static
void
mms_task_http_run(
    MMSTask* task)
{
    MMSTaskHttp* self = THIS(task);

    mms_task_set_state(task,
        (self->priv->connection_type == MMS_CONNECTION_TYPE_USER) ?
        MMS_TASK_STATE_NEED_USER_CONNECTION : MMS_TASK_STATE_NEED_CONNECTION);
}

static
void
mms_task_http_network_unavailable(
    MMSTask* task,
    gboolean can_retry)
{
    if (can_retry) {
        mms_task_http_finish_transfer(THIS(task));
        mms_task_set_state(task, MMS_TASK_STATE_SLEEP);
    } else {
        mms_task_cancel(task);
    }
}

static
void
mms_task_http_cancel(
    MMSTask* task)
{
    MMSTaskHttp* self = THIS(task);

    mms_task_http_finish_transfer(self);
    mms_task_http_set_state(self, MMS_HTTP_DONE, SOUP_STATUS_NONE);
    MMS_TASK_CLASS(PARENT_CLASS)->fn_cancel(task);
}

/**
 * First stage of deinitialization (release all references).
 * May be called more than once in the lifetime of the object.
 */
static
void
mms_task_http_dispose(
    GObject* object)
{
    MMSTaskHttp* self = THIS(object);

    mms_task_http_finish_transfer(self);
    G_OBJECT_CLASS(PARENT_CLASS)->dispose(object);
}

/**
 * Final stage of deinitialization
 */
static
void
mms_task_http_finalize(
    GObject* object)
{
    MMSTaskHttp* self = THIS(object);
    MMSTaskHttpPriv* priv = self->priv;

    GASSERT(!priv->tx);
    if (!task_config(&self->task)->keep_temp_files) {
        mms_remove_file_and_dir(priv->send_path);
        mms_remove_file_and_dir(priv->receive_path);
    }
    g_free(priv->uri);
    g_free(priv->transfer_type);
    g_free(priv->send_path);
    g_free(priv->receive_path);
    g_free(priv->receive_file);
    mms_transfer_list_unref(self->transfers);
    G_OBJECT_CLASS(PARENT_CLASS)->finalize(object);
}

/**
 * Per class initializer
 */
static
void
mms_task_http_class_init(
    MMSTaskHttpClass* klass)
{
    GObjectClass* object_class = G_OBJECT_CLASS(klass);
    MMSTaskClass* task_class = &klass->task;

#if SOUP_MAJOR_VERSION >= 3
    mms_resolver_init();
#endif
    g_type_class_add_private(klass, sizeof(MMSTaskHttpPriv));
    task_class->fn_run = mms_task_http_run;
    task_class->fn_transmit = mms_task_http_transmit;
    task_class->fn_network_unavailable = mms_task_http_network_unavailable;
    task_class->fn_cancel = mms_task_http_cancel;
    object_class->dispose = mms_task_http_dispose;
    object_class->finalize = mms_task_http_finalize;
}

/**
 * Per instance initializer
 */
static
void
mms_task_http_init(
    MMSTaskHttp* self)
{
    self->priv = G_TYPE_INSTANCE_GET_PRIVATE(self, THIS_TYPE,
        MMSTaskHttpPriv);
}

/**
 * Create MMS http task
 */
void*
mms_task_http_alloc(
    GType type,                 /* Zero for MMS_TYPE_TASK_HTTP       */
    MMSSettings* settings,      /* Settings                          */
    MMSHandler* handler,        /* MMS handler                       */
    MMSTransferList* transfers, /* Transfer list                     */
    const char* name,           /* Task name (and transfer type)     */
    const char* id,             /* Database message id               */
    const char* imsi,           /* IMSI associated with the message  */
    const char* uri,            /* NULL to use MMSC URL              */
    const char* receive_file,   /* File to write data to (optional)  */
    const char* send_file,      /* File to read data from (optional) */
    MMS_CONNECTION_TYPE ct)
{
    MMSTaskHttp* self = mms_task_alloc(type ? type : THIS_TYPE,
        settings, handler, name, id, imsi);
    MMSTaskHttpPriv* priv = self->priv;

    self->transfers = mms_transfer_list_ref(transfers);
    priv->uri = g_strdup(uri);
    priv->receive_file = g_strdup(receive_file);
    priv->transfer_type = g_strdup(name);
    priv->connection_type = ct;
    if (send_file) {
        priv->send_path = mms_task_file(&self->task, send_file);
        GASSERT(g_file_test(priv->send_path, G_FILE_TEST_IS_REGULAR));
    }
    return self;
}

void*
mms_task_http_alloc_with_parent(
    GType type,                 /* Zero for MMS_TYPE_TASK_HTTP       */
    MMSTask* parent,            /* Parent task                       */
    MMSTransferList* transfers, /* Transfer list                     */
    const char* name,           /* Task name                         */
    const char* uri,            /* NULL to use MMSC URL              */
    const char* receive_file,   /* File to write data to (optional)  */
    const char* send_file)      /* File to read data from (optional) */
{
    return mms_task_http_alloc(type, parent->settings, parent->handler,
        transfers, name, parent->id, parent->imsi, uri, receive_file,
        send_file, MMS_CONNECTION_TYPE_AUTO);
}

/*
 * Local Variables:
 * mode: C
 * c-basic-offset: 4
 * indent-tabs-mode: nil
 * End:
 */
