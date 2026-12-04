/*
 * Copyright (C) 2026 Jolla Mobile Ltd
 * Copyright (C) 2016 Jolla Ltd.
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

#define GLOG_MODULE_NAME mms_connection_log

#include "mms_engine_connection.h"

#include "mms_connman.h"
#include "mms_lib_log.h"

#include <gofonoext_mm.h>
#include <gofono_connmgr.h>
#include <gofono_connctx.h>
#include <gutil_log.h>
#include <gutil_strv.h>

enum mm_handler_id {
    MM_HANDLER_VALID,
    MM_HANDLER_MMS_IMSI,
    MM_HANDLER_COUNT
};

enum connmgr_handler_id {
    CONNMGR_HANDLER_VALID,
    CONNMGR_HANDLER_ATTACHED,
    CONNMGR_HANDLER_COUNT
};

enum context_handler_id {
    CONTEXT_HANDLER_VALID,
    CONTEXT_HANDLER_ACTIVE,
    CONTEXT_HANDLER_INTERFACE,
    CONTEXT_HANDLER_SETTINGS,
    CONTEXT_HANDLER_MMS_PROXY,
    CONTEXT_HANDLER_MMS_CENTER,
    CONTEXT_HANDLER_ACTIVATE_FAILED,
    CONTEXT_HANDLER_COUNT
};

typedef struct mms_engine_connection {
    MMSConnection connection;
    MMSConnMan* cm;
    OfonoExtModemManager* mm;
    OfonoConnCtx* context;
    OfonoConnMgr* connmgr;
    gulong mm_handler_id[MM_HANDLER_COUNT];
    gulong context_handler_id[CONTEXT_HANDLER_COUNT];
    gulong connmgr_handler_id[CONNMGR_HANDLER_COUNT];
    char* imsi;
    char* path;
    char* address;
    char** dns;
} MMSEngineConnection;

#define PARENT_CLASS mms_engine_connection_parent_class
#define THIS_TYPE mms_engine_connection_get_type()
#define THIS(obj) G_TYPE_CHECK_INSTANCE_CAST(obj, \
        THIS_TYPE, MMSEngineConnection)

typedef MMSConnectionClass MMSEngineConnectionClass;
G_DEFINE_TYPE(MMSEngineConnection, mms_engine_connection, MMS_TYPE_CONNECTION)

static
void
mms_engine_connection_disconnect(
    MMSEngineConnection* self)
{
    ofonoext_mm_remove_all_handlers(self->mm, self->mm_handler_id);
    ofono_connmgr_remove_all_handlers(self->connmgr, self->connmgr_handler_id);
    ofono_connctx_remove_all_handlers(self->context, self->context_handler_id);
}

static
void
mms_engine_connection_disconnect_connmgr(
    MMSEngineConnection* self,
    enum connmgr_handler_id id)
{
    if (self->connmgr_handler_id[id]) {
        ofono_connmgr_remove_handler(self->connmgr,
            self->connmgr_handler_id[id]);
        self->connmgr_handler_id[id] = 0;
    }
}

static
void
mms_engine_connection_disconnect_context(
    MMSEngineConnection* self,
    enum context_handler_id id)
{
    if (self->context_handler_id[id]) {
        ofono_connctx_remove_handler(self->context,
            self->context_handler_id[id]);
        self->context_handler_id[id] = 0;
    }
}

static
void
mms_engine_connection_reset_mms_imsi_done(
    OfonoExtModemManager* mm,
    const char* path,
    const GError* error,
    void* arg)
{
    MMSEngineConnection* self = THIS(arg);
    GDEBUG("Released %s", self->path);
    mms_connman_busy_dec(self->cm);
    mms_connection_unref(&self->connection);
}

static
gboolean
mms_engine_connection_set_state(
    MMSEngineConnection* self,
    MMS_CONNECTION_STATE state)
{
    if (self->connection.state != state) {
        if (self->connection.state == MMS_CONNECTION_STATE_FAILED ||
            self->connection.state == MMS_CONNECTION_STATE_CLOSED) {
            /* These are terminal states, can't change those */
            return FALSE;
        } else if (self->connection.state > state) {
            /* Can't move back to a previous state */
            return FALSE;
        }
        if (state == MMS_CONNECTION_STATE_FAILED ||
            state == MMS_CONNECTION_STATE_CLOSED) {

            if (self->path) {
                /* Tell ofono that this SIM is no longer reserved for MMS.
                 * Bump the reference while this D-Bus call is pending */
                mms_connection_ref(&self->connection);
                mms_connman_busy_inc(self->cm);
                ofonoext_mm_set_mms_imsi_full(self->mm, "",
                    mms_engine_connection_reset_mms_imsi_done, self);
            }

            /* Stop listening for property changes */
            mms_engine_connection_disconnect(self);
        }
        mms_connection_set_state(&self->connection, state);
    }
    return TRUE;
}

static
void
mms_engine_connection_cancel(
    MMSEngineConnection* self)
{
    if (self->connection.state <= MMS_CONNECTION_STATE_OPENING &&
        mms_engine_connection_set_state(self, MMS_CONNECTION_STATE_FAILED)) {
        GDEBUG("Connection %s cancelled", self->connection.imsi);
    } else {
        mms_engine_connection_set_state(self, MMS_CONNECTION_STATE_CLOSED);
    }
}

static
void
mms_engine_connection_cancel_if_invalid(
    OfonoObject* obj,
    void* arg)
{
    if (!obj->valid) {
        GVERBOSE_("oops!");
        mms_engine_connection_cancel(THIS(arg));
    }
}

static
void
mms_engine_connection_active_changed(
    OfonoConnCtx* context,
    void* arg)
{
    MMSEngineConnection* self = THIS(arg);

    GASSERT(self->context == context);
    if (context->active) {
        GDEBUG("Connection %s opened", self->connection.imsi);
        mms_engine_connection_set_state(self, MMS_CONNECTION_STATE_OPEN);
    } else {
        mms_engine_connection_disconnect_context(self, CONTEXT_HANDLER_ACTIVE);
        mms_engine_connection_set_state(self, MMS_CONNECTION_STATE_CLOSED);
    }
}

static
void
mms_engine_connection_interface_changed(
    OfonoConnCtx* context,
    void* arg)
{
    MMSEngineConnection* self = THIS(arg);

    GASSERT(self->context == context);
    if (context->ifname) {
        self->connection.netif = context->ifname;
        GDEBUG("Interface: %s", self->connection.netif);
    } else {
        self->connection.netif = NULL;
    }
}

static
void
mms_engine_connection_update_settings(
    MMSEngineConnection* self)
{
    const OfonoConnCtxSettings* settings = self->context->settings;

    g_free(self->address);
    if (settings && settings->address && settings->address[0]) {
        self->address = g_strdup(settings->address);
    } else {
        self->address = NULL;
    }
    self->connection.address = self->address;

    g_strfreev(self->dns);
    if (settings && settings->dns && settings->dns[0]) {
        self->dns = g_strdupv((char**)settings->dns);
    } else {
        self->dns = NULL;
    }
    self->connection.dns = (const char* const*)self->dns;
}

static
void
mms_engine_connection_settings_changed(
    OfonoConnCtx* context,
    void* arg)
{
    mms_engine_connection_update_settings(THIS(arg));
}

static
void
mms_engine_connection_mms_proxy_changed(
    OfonoConnCtx* context,
    void* arg)
{
    MMSEngineConnection* self = THIS(arg);

    GASSERT(self->context == context);
    if (context->mms_proxy) {
        self->connection.mmsproxy = context->mms_proxy;
        GDEBUG("MessageProxy: %s", self->connection.mmsproxy);
    } else {
        self->connection.mmsproxy = NULL;
    }
}

static
void
mms_engine_connection_mms_center_changed(
    OfonoConnCtx* context,
    void* arg)
{
    MMSEngineConnection* self = THIS(arg);

    GASSERT(self->context == context);
    if (context->mms_center) {
        self->connection.mmsc = context->mms_center;
        GDEBUG("MessageCenter: %s", self->connection.mmsc);
    } else {
        self->connection.mmsc = NULL;
    }
}

static
void
mms_engine_connection_activate_failed(
    OfonoConnCtx* context,
    const GError* error,
    void* arg)
{
    MMSEngineConnection* self = THIS(arg);

    GASSERT(self->context == context);
    mms_engine_connection_cancel(self);
}

static
void
mms_engine_connection_check_context(
    MMSEngineConnection* self)
{
    if (self->connection.state == MMS_CONNECTION_STATE_OPENING) {
        OfonoConnCtx* context = self->context;

        if (ofono_connctx_valid(context) && context->active) {
            /* Already connected */
            mms_engine_connection_set_state(self, MMS_CONNECTION_STATE_OPEN);
        } else {
            OfonoConnMgr* connmgr = self->connmgr;
            if (ofono_connmgr_valid(connmgr) && connmgr->attached) {
                GDEBUG("Activate %s", ofono_connctx_path(context));
                ofono_connctx_activate(context);
            }
        }
    }
}

static
void
mms_engine_connection_connmgr_attached_changed(
    OfonoConnMgr* connmgr,
    void* arg)
{
    MMSEngineConnection* self = THIS(arg);

    GDEBUG("Data registration %s for %s", connmgr->attached ? "on" : "off",
        ofono_connmgr_path(connmgr));
    mms_engine_connection_check_context(self);
}

static
void
mms_engine_connection_setup_context(
    MMSEngineConnection* self)
{
    MMSConnection* conn = &self->connection;
    OfonoConnCtx* context = self->context;

    /* From this point on, cancel the connection if OfonoConnMgr becomes
     * invalid (which would probably mean SIM removal or ofono crash) */
    mms_engine_connection_disconnect_context(self, CONTEXT_HANDLER_VALID);
    self->context_handler_id[CONTEXT_HANDLER_VALID] =
        ofono_object_add_valid_changed_handler(
            ofono_connctx_object(self->context),
            mms_engine_connection_cancel_if_invalid, self);

    /* Capture the current context state */
    if (context->mms_proxy && context->mms_proxy[0]) {
        conn->mmsproxy = context->mms_proxy;
        GDEBUG("MessageProxy: %s", conn->mmsproxy);
    }
    if (context->mms_center && context->mms_center[0]) {
        conn->mmsc = context->mms_center;
        GDEBUG("MessageCenter: %s", conn->mmsc);
    }
    if (context->ifname && context->ifname[0]) {
        conn->netif = context->ifname;
        GDEBUG("Interface: %s", conn->netif);
    }
    mms_engine_connection_update_settings(self);

    /* Track context property changes */
    self->context_handler_id[CONTEXT_HANDLER_ACTIVE] =
        ofono_connctx_add_active_changed_handler(context,
        mms_engine_connection_active_changed, self);
    self->context_handler_id[CONTEXT_HANDLER_INTERFACE] =
        ofono_connctx_add_interface_changed_handler(context,
        mms_engine_connection_interface_changed, self);
    self->context_handler_id[CONTEXT_HANDLER_SETTINGS] =
        ofono_connctx_add_settings_changed_handler(context,
        mms_engine_connection_settings_changed, self);
    self->context_handler_id[CONTEXT_HANDLER_MMS_PROXY] =
        ofono_connctx_add_mms_proxy_changed_handler(context,
        mms_engine_connection_mms_proxy_changed, self);
    self->context_handler_id[CONTEXT_HANDLER_MMS_CENTER] =
        ofono_connctx_add_mms_center_changed_handler(context,
        mms_engine_connection_mms_center_changed, self);

    /* Will most likely need this one too */
    self->context_handler_id[CONTEXT_HANDLER_ACTIVATE_FAILED] =
        ofono_connctx_add_activate_failed_handler(context,
        mms_engine_connection_activate_failed, self);

    /* And start tracking the data registration state */
    self->connmgr_handler_id[CONNMGR_HANDLER_ATTACHED] =
        ofono_connmgr_add_attached_changed_handler(self->connmgr,
        mms_engine_connection_connmgr_attached_changed, self);

    /* Check if we can actually connect */
    mms_engine_connection_check_context(self);
}

static
void
mms_engine_connection_context_valid_changed(
    OfonoConnCtx* context,
    void* arg)
{
    MMSEngineConnection* self = THIS(arg);

    GASSERT(self->connection.state == MMS_CONNECTION_STATE_OPENING);
    if (ofono_connctx_valid(context)) {
        mms_engine_connection_setup_context(self);
    }
}

static
void
mms_engine_connection_init_context(
    MMSEngineConnection* self)
{
    GASSERT(ofono_connmgr_valid(self->connmgr));
    GASSERT(!self->context);

    /* From this point on, cancel the connection if OfonoConnMgr becomes
     * invalid (which would probably mean SIM removal or ofono crash) */
    mms_engine_connection_disconnect_connmgr(self, CONNMGR_HANDLER_VALID);
    self->connmgr_handler_id[CONNMGR_HANDLER_VALID] =
        ofono_object_add_valid_changed_handler(
            ofono_connmgr_object(self->connmgr),
            mms_engine_connection_cancel_if_invalid, self);

    /* ofono_connctx_ref has no problem with a NULL pointer */
    self->context = ofono_connctx_ref(ofono_connmgr_get_context_for_type(
        self->connmgr, OFONO_CONNCTX_TYPE_MMS));
    if (self->context) {
        GDEBUG("MMS context %s", ofono_connctx_path(self->context));
        if (ofono_connctx_valid(self->context)) {
            mms_engine_connection_setup_context(self);
        } else {
            self->context_handler_id[CONTEXT_HANDLER_VALID] =
                ofono_connctx_add_valid_changed_handler(self->context,
                mms_engine_connection_context_valid_changed, self);
        }
    } else {
        GWARN("No MMS context");
        mms_engine_connection_cancel(self);
    }
}

static
void
mms_engine_connection_connmgr_valid_changed(
    OfonoConnMgr* connmgr,
    void* arg)
{
    MMSEngineConnection* self = THIS(arg);

    GASSERT(self->connection.state == MMS_CONNECTION_STATE_OPENING);
    if (ofono_connmgr_valid(connmgr)) {
        mms_engine_connection_init_context(self);
    }
}

static
void
mms_engine_connection_mms_imsi_changed(
    OfonoExtModemManager* mm,
    void* arg)
{
    MMSEngineConnection* self = THIS(arg);

    if (mm->valid && g_strcmp0(mm->mms_imsi, self->connection.imsi)) {
        GVERBOSE_("%s", mm->mms_imsi);
        mms_engine_connection_cancel(self);
    }
}

static
void
mms_engine_connection_set_mms_imsi_done(
    OfonoExtModemManager* mm,
    const char* path,
    const GError* error,
    void* arg)
{
    MMSEngineConnection* self = THIS(arg);
    if (error) {
        mms_engine_connection_cancel(self);
    } else {
        GDEBUG("MMS modem path %s", path);
        GASSERT(!self->path);
        GASSERT(!self->connmgr);
        self->path = g_strdup(path);

        if (self->connection.state == MMS_CONNECTION_STATE_OPENING) {
            self->connmgr = ofono_connmgr_new(path);

            /* Cancel connection if MMS SIM changes */
            self->mm_handler_id[MM_HANDLER_MMS_IMSI] =
                ofonoext_mm_add_mms_imsi_changed_handler(mm,
                mms_engine_connection_mms_imsi_changed, self);

            if (ofono_connmgr_valid(self->connmgr)) {
                mms_engine_connection_init_context(self);
            } else {
                /* Wait for OfonoConnMgr to become valid */
                self->connmgr_handler_id[CONNMGR_HANDLER_VALID] =
                    ofono_connmgr_add_valid_changed_handler(self->connmgr,
                    mms_engine_connection_connmgr_valid_changed, self);
            }
        } else {
            /* Connection has been cancelled, release the slot */
            GDEBUG("Canceled, releasing %s", path);
            mms_connection_ref(&self->connection);
            mms_connman_busy_inc(self->cm);
            ofonoext_mm_set_mms_imsi_full(self->mm, "",
                mms_engine_connection_reset_mms_imsi_done, self);
        }
    }
    /* Release the reference */
    mms_connman_busy_dec(self->cm);
    mms_connection_unref(&self->connection);
}

static
void
mms_engine_connection_cancel_if_mm_invalid(
    OfonoExtModemManager* mm,
    void* arg)
{
    if (!mm->valid) {
        GVERBOSE_("oops!");
        mms_engine_connection_cancel(THIS(arg));
    }
}

static
void
mms_engine_connection_request_sim(
    MMSEngineConnection* self)
{
    /* Cancel the connection if OfonoExtModemManager becomes invalid */
    GASSERT(self->mm->valid);
    ofonoext_mm_remove_handler(self->mm,
        self->mm_handler_id[MM_HANDLER_VALID]);
    self->mm_handler_id[MM_HANDLER_VALID] =
        ofonoext_mm_add_valid_changed_handler(self->mm,
        mms_engine_connection_cancel_if_mm_invalid, self);

    /* Bump the reference while this D-Bus call is pending */
    mms_connection_ref(&self->connection);
    mms_connman_busy_inc(self->cm);
    ofonoext_mm_set_mms_imsi_full(self->mm, self->imsi,
        mms_engine_connection_set_mms_imsi_done, self);
}

static
void
mms_engine_connection_mm_valid_changed(
    OfonoExtModemManager* mm,
    void* arg)
{
    GVERBOSE_("%p %d", arg, mm->valid);
    if (mm->valid) {
        mms_engine_connection_request_sim(arg);
    }
}

MMSConnection*
mms_engine_connection_new(
    MMSConnMan* cm,
    const char* imsi,
    MMS_CONNECTION_TYPE type)
{
    MMSEngineConnection* self = g_object_new(THIS_TYPE, NULL);
    MMSConnection* conn = &self->connection;

    GVERBOSE_("%p %s", self, imsi);
    conn->type = type;
    conn->imsi = self->imsi = g_strdup(imsi);
    conn->state = MMS_CONNECTION_STATE_OPENING;
    self->mm = ofonoext_mm_new();
    self->cm = mms_connman_ref(cm);

    if (self->mm->valid) {
        mms_engine_connection_request_sim(self);
    } else {
        self->mm_handler_id[MM_HANDLER_VALID] =
            ofonoext_mm_add_valid_changed_handler(self->mm,
            mms_engine_connection_mm_valid_changed, self);
    }

    return &self->connection;
}

static
void
mms_engine_connection_close(
    MMSConnection* connection)
{
    MMSEngineConnection* self = THIS(connection);
    OfonoConnCtx* context = self->context;

    if (ofono_connctx_valid(context) && context->active) {
        GDEBUG("Deactivate %s", ofono_connctx_path(context));
        ofono_connctx_deactivate(context);
    } else {
        mms_engine_connection_cancel(self);
    }
}

/**
 * First stage of deinitialization (release all references).
 * May be called more than once in the lifetime of the object.
 */
static
void
mms_engine_connection_dispose(
    GObject* object)
{
    MMSEngineConnection* self = THIS(object);

    GVERBOSE_("%p %s", self, self->imsi);
    GASSERT(!mms_connection_is_active(&self->connection));
    mms_engine_connection_disconnect(self);
    if (self->context) {
        if (mms_connection_is_active(&self->connection) &&
            self->context->active) {
            ofono_connctx_deactivate(self->context);
        }
        ofono_connctx_unref(self->context);
        self->context = NULL;
    }
    self->connection.netif = NULL;
    self->connection.address = NULL;
    G_OBJECT_CLASS(PARENT_CLASS)->dispose(object);
}

/**
 * Final stage of deinitialization
 */
static
void
mms_engine_connection_finalize(
    GObject* object)
{
    MMSEngineConnection* self = THIS(object);

    GVERBOSE_("%p %s", self, self->imsi);
    ofono_connmgr_unref(self->connmgr);
    ofono_connctx_unref(self->context);
    ofonoext_mm_unref(self->mm);
    mms_connman_unref(self->cm);
    g_free(self->imsi);
    g_free(self->path);
    g_free(self->address);
    g_strfreev(self->dns);
    G_OBJECT_CLASS(PARENT_CLASS)->finalize(object);
}

/**
 * Per class initializer
 */
static
void
mms_engine_connection_class_init(
    MMSEngineConnectionClass* klass)
{
    GObjectClass* object_class = G_OBJECT_CLASS(klass);

    klass->fn_close = mms_engine_connection_close;
    object_class->dispose = mms_engine_connection_dispose;
    object_class->finalize = mms_engine_connection_finalize;
}

/**
 * Per instance initializer
 */
static
void
mms_engine_connection_init(
    MMSEngineConnection* self)
{
    GVERBOSE_("%p", self);
}

/*
 * Local Variables:
 * mode: C
 * c-basic-offset: 4
 * indent-tabs-mode: nil
 * End:
 */
