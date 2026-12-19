#include "cpdb-frontend.h"
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <stdbool.h>
#include <gio/gunixfdlist.h>
#include <gio/gunixoutputstream.h>

#define CPDB_FALLBACK_LOCALE "en"

static void                 fetchPrinterListFromBackend     (cpdb_frontend_obj_t *      frontend_obj,
                                                             const char *               backend);
                                             
static GList *              cpdbLoadDefaultPrinters         (const char *               path);

static int                  cpdbSetDefaultPrinter           (const char *               path,
                                                             cpdb_printer_obj_t *       printer_obj);

static void                 cpdbDeleteTranslations          (cpdb_printer_obj_t *       printer_obj);

static void                 unpack_options               (int                        num_options,
                                                             GVariant *                 var,
                                                             int                        num_media,
                                                             GVariant *                 media_var,
                                                             cpdb_options_t *           options);

static void                 unpack_capabilities         (int                        num_capabilities,
                                                             GVariant *                 var,
                                                             int                        num_media,
                                                             GVariant *                 media_var,
                                                             cpdb_capabilities_t *      capabilities);
static GHashTable *         unpack_translations          (GVariant *                 translations);
static void                 add_to_hash_table               (gpointer                   key,
                                                              gpointer                   value, 
                                                              gpointer                   user_data);
static cpdb_capabilities_t *options_to_capabilities         (cpdb_options_t *           opts);

static char *           lang_base                        (const char *               locale);

static gboolean          cpdbTrUsable                       (const char *               translation,
                                                             const char *               raw_name);

static char *           tr_fetch_option                   (cpdb_printer_obj_t *       p,
                                                             const char *               option_name,
                                                             const char *               unused,
                                                             const char *               locale);

static char *           tr_fetch_choice                   (cpdb_printer_obj_t *       p,
                                                             const char *               choice_name,
                                                             const char *               option_name,
                                                             const char *               locale);

static char *           tr_fetch_group                    (cpdb_printer_obj_t *       p,
                                                             const char *               group_name,
                                                             const char *               unused,
                                                             const char *               locale);

static char *           tr_ladder                        (cpdb_printer_obj_t *       p,
                                                             const char *               raw_name,
                                                             const char *               locale,
                                                             char *                     cache_key,
                                                             const char *               extra,
                                                             char *                   (*fetch)(cpdb_printer_obj_t *,
                                                                                             const char *,
                                                                                             const char *,
                                                                                             const char *),
                                                             cpdb_translation_quality_t *quality);

static cpdb_capabilities_t *fetch_capabilities           (cpdb_printer_obj_t *       p,
                                                             const char *               locale);

static void             cpdbMergeTranslationTiers           (cpdb_capabilities_t *      caps,
                                                             cpdb_capabilities_t *      base_caps,
                                                             cpdb_capabilities_t *      en_caps);

/**
________________________________________________ cpdb_frontend_obj_t __________________________________________

**/

static void free_printer_object(void* printer)
{
    cpdbDeletePrinterObj(printer);
}

cpdb_frontend_obj_t *cpdbGetNewFrontendObj(cpdb_printer_callback printer_cb)
{
    cpdb_frontend_obj_t *f = g_new0(cpdb_frontend_obj_t, 1);
    
    f->connection = NULL;
    f->printer_cb = printer_cb ? printer_cb : cpdbPrinterCallback;
    f->num_backends = 0;
    f->backend = g_hash_table_new_full(g_str_hash,
                                       g_str_equal,
                                       free,
                                       g_object_unref);
    f->num_printers = 0;
    f->printer = g_hash_table_new_full(g_str_hash,
                                       g_str_equal,
                                       free,
                                       free_printer_object);
    f->last_saved_settings = cpdbReadSettingsFromDisk();
    return f;
}

void cpdbDeleteFrontendObj(cpdb_frontend_obj_t *f)
{
    if (f == NULL)
        return;
    logdebug("Deleting frontend obj \n");

    cpdbDisconnectFromDBus(f);


    if (f->backend)
        g_hash_table_destroy(f->backend);
    if (f->printer)
        g_hash_table_destroy(f->printer);
    if (f->last_saved_settings)
        cpdbDeleteSettings(f->last_saved_settings);
    
    free(f);
}

void cpdbPrinterCallback(cpdb_frontend_obj_t *f, cpdb_printer_obj_t *p, cpdb_printer_update_t change)
{
    switch(change)
    {
    case CPDB_CHANGE_PRINTER_ADDED:
        g_message("Added printer %s : %s!\n", p->name, p->backend_name);
        break;

    case CPDB_CHANGE_PRINTER_REMOVED:
        g_message("Removed printer %s : %s!\n", p->name, p->backend_name);
        break;
    
    case CPDB_CHANGE_PRINTER_STATE_CHANGED:
        g_message("Printer state changed for %s : %s to \"%s\"", p->name, p->backend_name, p->state);
        break;
    }
}

void cpdbOnPrinterAdded(GDBusConnection *connection,
                        const gchar *sender_name,
                        const gchar *object_path,
                        const gchar *interface_name,
                        const gchar *signal_name,
                        GVariant *parameters,
                        gpointer user_data)
{
    cpdb_frontend_obj_t *f = (cpdb_frontend_obj_t *)user_data;
    cpdb_printer_obj_t *p = cpdbGetNewPrinterObj();
    
    /* If some previously saved settings were retrieved, 
     * use them in this new cpdb_printer_obj_t */
    if (f->last_saved_settings != NULL)
    {
        cpdbCopySettings(f->last_saved_settings, p->settings);
    }
    cpdbFillBasicOptions(p, parameters);
    cpdbAddPrinter(f, p);
    f->printer_cb(f, p, CPDB_CHANGE_PRINTER_ADDED);
}

void cpdbOnPrinterRemoved(GDBusConnection *connection,
                          const gchar *sender_name,
                          const gchar *object_path,
                          const gchar *interface_name,
                          const gchar *signal_name,
                          GVariant *parameters,
                          gpointer user_data)
{
    cpdb_frontend_obj_t *f = (cpdb_frontend_obj_t *)user_data;
    char *printer_id;
    char *backend_name;
    
    g_variant_get(parameters, "(ss)", &printer_id, &backend_name);
    cpdb_printer_obj_t *p = cpdbRemovePrinter(f, printer_id, backend_name);
    if (p == NULL)
    {
        g_free(printer_id);
        g_free(backend_name);
        return;
    }
    f->printer_cb(f, p, CPDB_CHANGE_PRINTER_REMOVED);
    cpdbDeletePrinterObj(p);
    g_free(printer_id);
    g_free(backend_name);
}

void cpdbOnPrinterStateChanged(GDBusConnection *connection,
                               const gchar *sender_name,
                               const gchar *object_path,
                               const gchar *interface_name,
                               const gchar *signal_name,
                               GVariant *parameters,
                               gpointer user_data)
{
    cpdb_frontend_obj_t *f = (cpdb_frontend_obj_t *) user_data;
    gboolean printer_is_accepting_jobs;
    char *printer_id, *printer_state, *backend_name;

    g_variant_get(parameters, "(ssbs)", &printer_id, &printer_state,
                    &printer_is_accepting_jobs, &backend_name);
    cpdb_printer_obj_t *p = cpdbFindPrinterObj(f, printer_id, backend_name);
    if (p == NULL)
    {
        g_free(printer_id);
        g_free(printer_state);
        g_free(backend_name);
        return;
    }
    if (p->state)
        free(p->state);
    p->state = g_strdup(printer_state);
    p->accepting_jobs = printer_is_accepting_jobs;
    f->printer_cb(f, p, CPDB_CHANGE_PRINTER_STATE_CHANGED);
    g_free(printer_id);
    g_free(printer_state);
    g_free(backend_name);
}

GDBusConnection *cpdbGetDbusConnection()
{
    gchar *bus_addr;
    GError *error = NULL;
    GDBusConnection *connection;
    
    bus_addr = g_dbus_address_get_for_bus_sync(G_BUS_TYPE_SESSION,
                                               NULL,
                                               &error);
    
    connection = g_dbus_connection_new_for_address_sync(bus_addr,
                                                        G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT |
                                                        G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION,
                                                        NULL,
                                                        NULL,
                                                        &error);

    g_free(bus_addr);
    if (error)
    {
        logerror("Error acquiring bus connection : %s\n", error->message);
        g_error_free(error);
        return NULL;
    }
    logdebug("Acquired bus connection\n");
    return connection;
}

static void subscribe_printer_signals(cpdb_frontend_obj_t *f)
{
    guint id;

    id = g_dbus_connection_signal_subscribe(f->connection,
                                       NULL,                            //Sender name
                                       "org.openprinting.PrintBackend", //Sender interface
                                       CPDB_SIGNAL_PRINTER_ADDED,       //Signal name
                                       NULL,                            /**match on all object paths**/
                                       NULL,                            /**match on all arguments**/
                                       0,                               //Flags
                                       cpdbOnPrinterAdded,                //callback
                                       f,                            //user_data
                                       NULL);
    f->dbus_subscriptions = g_slist_prepend(f->dbus_subscriptions, GUINT_TO_POINTER(id));

    id = g_dbus_connection_signal_subscribe(f->connection,
                                       NULL,                            //Sender name
                                       "org.openprinting.PrintBackend", //Sender interface
                                       CPDB_SIGNAL_PRINTER_REMOVED,     //Signal name
                                       NULL,                            /**match on all object paths**/
                                       NULL,                            /**match on all arguments**/
                                       0,                               //Flags
                                       cpdbOnPrinterRemoved,              //callback
                                       f,                            //user_data
                                       NULL);
    f->dbus_subscriptions = g_slist_prepend(f->dbus_subscriptions, GUINT_TO_POINTER(id));

    id = g_dbus_connection_signal_subscribe(f->connection,
                                       NULL,                                //Sender name
                                       "org.openprinting.PrintBackend",     //Sender interface
                                       CPDB_SIGNAL_PRINTER_STATE_CHANGED,   //Signal name
                                       NULL,                                /**match on all object paths**/
                                       NULL,                                /**match on all arguments**/
                                       0,                                   //Flags
                                       cpdbOnPrinterStateChanged,            //callback
                                       f,                                //user_data
                                       NULL);
    f->dbus_subscriptions = g_slist_prepend(f->dbus_subscriptions, GUINT_TO_POINTER(id));
}

void cpdbConnectToDBus(cpdb_frontend_obj_t *f)
{
    if ((f->connection = cpdbGetDbusConnection()) == NULL)
    {
        loginfo("Couldn't connect to DBus\n");
        return;
    }

    subscribe_printer_signals(f);

    cpdbActivateBackends(f); 
    
}

typedef struct
{
    cpdb_frontend_obj_t *f;
    cpdb_async_frontend_callback caller_cb;
    void *user_data;
} cpdb_async_connect_obj_t;

static void async_connect_cb (GObject *source_object, GAsyncResult *res, gpointer user_data)
{
    cpdb_async_connect_obj_t *a = user_data;
    cpdb_frontend_obj_t *f = a->f;
    GError *error = NULL;

    f->connection = g_dbus_connection_new_for_address_finish (res, &error);
    if (f->connection == NULL)
    {
        logerror("Error acquiring bus connection : %s\n",
                 error ? error->message : "unknown error");
        g_clear_error(&error);
        if (a->caller_cb)
            a->caller_cb(f, FALSE, a->user_data);
        g_free(a);
        return;
    }

    logdebug("Acquired bus connection\n");
    subscribe_printer_signals(f);
    cpdbActivateBackendsAsync(f, a->caller_cb, a->user_data);
    g_free(a);
}

void cpdbConnectToDBusAsync(cpdb_frontend_obj_t *f,
                            cpdb_async_frontend_callback caller_cb,
                            void *user_data)
{
    gchar *bus_addr;
    GError *error = NULL;
    cpdb_async_connect_obj_t *a;

    if (f == NULL)
    {
        logwarn("Invalid parameters: cpdbConnectToDBusAsync()\n");
        if (caller_cb)
            caller_cb(f, FALSE, user_data);
        return;
    }

    /* This only reads local environment/config, it is not a D-Bus round trip,
     * so it cannot block on a backend. The connection itself is created
     * asynchronously below. */
    bus_addr = g_dbus_address_get_for_bus_sync(G_BUS_TYPE_SESSION, NULL, &error);
    if (bus_addr == NULL)
    {
        logerror("Error acquiring bus address : %s\n",
                 error ? error->message : "unknown error");
        g_clear_error(&error);
        if (caller_cb)
            caller_cb(f, FALSE, user_data);
        return;
    }

    a = g_new0(cpdb_async_connect_obj_t, 1);
    a->f = f;
    a->caller_cb = caller_cb;
    a->user_data = user_data;

    g_dbus_connection_new_for_address(bus_addr,
                                      G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT |
                                      G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION,
                                      NULL,
                                      NULL,
                                      async_connect_cb,
                                      a);

    g_free(bus_addr);
}

void stopListingLookup(gpointer key, gpointer value, gpointer user_data){
    PrintBackend *proxy = value;
    GError *error = NULL; 
    print_backend_call_do_listing_sync(proxy, false, NULL, &error);
    if (error) {
        logerror("Error in DBus call doListing: %s\n", error->message);
        g_error_free(error);
    }
}

void cpdbDisconnectFromDBus(cpdb_frontend_obj_t *f)
{
    if (f->connection == NULL || g_dbus_connection_is_closed(f->connection))
    {
        logwarn("Already disconnected from DBus\n");
        return;
    }

    for (GSList *sub = f->dbus_subscriptions; sub; sub = sub->next)
        g_dbus_connection_signal_unsubscribe (f->connection, GPOINTER_TO_UINT(sub->data));
    g_clear_pointer(&f->dbus_subscriptions, g_slist_free);
    g_hash_table_foreach(f->backend, stopListingLookup, NULL);
    g_dbus_connection_flush_sync(f->connection, NULL, NULL);
    g_dbus_connection_close_sync(f->connection, NULL, NULL);
    g_clear_object(&f->connection);
}

/* Ingest a "a(v)" printer list into the frontend. Shared by the synchronous
 * and asynchronous activation/refresh paths so printer handling stays in one
 * place. */
static void ingest_printer_list(cpdb_frontend_obj_t *f, GVariant *printers)
{
    GVariantIter iter;
    GVariant *printer;
    cpdb_printer_obj_t *p;

    g_variant_iter_init(&iter, printers);
    while (g_variant_iter_loop(&iter, "(v)", &printer))
    {
        p = cpdbGetNewPrinterObj();
        cpdbFillBasicOptions(p, printer);
        if (f->last_saved_settings != NULL)
            cpdbCopySettings(f->last_saved_settings, p->settings);
        if (!cpdbAddPrinter(f, p))
        {
            logerror("Couldn't add printer %s %s\n",
                     p->id ? p->id : "(unknown)",
                     p->backend_name ? p->backend_name : "(unknown)");
            cpdbDeletePrinterObj(p);
        }
    }
}

static void remove_stale_printers(cpdb_frontend_obj_t *f,
                                   const char *backend,
                                   GVariant *printers)
{
    GHashTable *reported;
    GHashTableIter iterator;
    GVariantIter vari;
    GVariant *printer;
    gpointer key, value;

    reported = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    g_variant_iter_init(&vari, printers);
    while (g_variant_iter_loop(&vari, "(v)", &printer))
    {
        GVariant *tuple = g_variant_get_variant(printer);
        const char *name = NULL;

        g_variant_get_child(tuple, 1, "&s", &name);
        if (name != NULL)
            g_hash_table_add(reported, g_strdup(name));
        g_variant_unref(tuple);
    }

    g_hash_table_iter_init(&iterator, f->printer);
    while (g_hash_table_iter_next(&iterator, &key, &value))
    {
        cpdb_printer_obj_t *printer_obj = value;

        if (strcmp(printer_obj->backend_name, backend) != 0
            || g_hash_table_contains(reported, printer_obj->name))
            continue;

        g_hash_table_iter_remove(&iterator);
        f->num_printers--;
    }

    g_hash_table_destroy(reported);
}

static void fetchPrinterListFromBackend(cpdb_frontend_obj_t *f, const char *backend)
{
    int num_printers;
    GVariantIter iter;
    GVariant *printers, *printer;
    PrintBackend *proxy;
    GError *error = NULL;
    cpdb_printer_obj_t *p;

    if ((proxy = g_hash_table_lookup(f->backend, backend)) == NULL)
    {
        logerror("Couldn't get %s proxy object\n", backend);
        return;
    }
    print_backend_call_get_all_printers_sync (proxy, &num_printers,
                                                &printers, NULL, &error);
    if (error)
    {
        logerror("Error getting %s printer list : %s\n", backend, error->message);
        g_error_free(error);
        return;
    }
    logdebug("Fetched %d printers from backend %s\n", num_printers, backend);
    ingest_printer_list(f, printers);
    g_variant_unref(printers);
}

bool cpdbRefreshPrinterList(cpdb_frontend_obj_t *f, const char *backend)
{ 
    int num_printers; 
    GVariantIter iter; 
    GVariant *printers, *printer;
    PrintBackend *proxy; 
    GError *error = NULL; 
    cpdb_printer_obj_t *p; 
 
    if ((proxy = g_hash_table_lookup(f->backend, backend)) == NULL) 
    { 
        logerror("Couldn't get %s proxy object\n", backend); 
        return false; 
    } 
    print_backend_call_get_all_printers_sync (proxy, &num_printers, 
                                                &printers, NULL, &error); 
    if (error) 
    { 
        logerror("Error getting %s printer list : %s\n", backend, error->message); 
        g_error_free(error);
        return false; 
    } 
    logdebug("Fetched %d printers from backend %s\n", num_printers, backend);
    ingest_printer_list(f, printers);
    remove_stale_printers(f, backend, printers);
    g_variant_unref(printers);
    return true;
}

typedef struct
{
    cpdb_frontend_obj_t *f;
    cpdb_async_frontend_callback caller_cb;
    void *user_data;
    char *backend;
} cpdb_async_refresh_obj_t;

static void async_refresh_printers_cb (PrintBackend *proxy,
                                       GAsyncResult *res,
                                       gpointer user_data)
{
    cpdb_async_refresh_obj_t *r = user_data;
    cpdb_frontend_obj_t *f = r->f;
    GError *error = NULL;
    GVariant *printers;
    int num_printers;
    gboolean success;

    success = print_backend_call_get_all_printers_finish(proxy, &num_printers,
                                                         &printers, res, &error);
    if (!success)
    {
        logerror("Error getting %s printer list : %s\n",
                 r->backend,
                 error ? error->message : "unknown error");
        g_clear_error(&error);
    }
    else
    {
        logdebug("Fetched %d printers from backend %s\n", num_printers, r->backend);
        ingest_printer_list(f, printers);
        remove_stale_printers(f, r->backend, printers);
        /* *_finish() transfers ownership of the printer list to us */
        g_variant_unref(printers);
    }

    if (r->caller_cb)
        r->caller_cb(f, success, r->user_data);

    g_free(r->backend);
    g_free(r);
}

void cpdbRefreshPrinterListAsync(cpdb_frontend_obj_t *f,
                                 const char *backend,
                                 cpdb_async_frontend_callback caller_cb,
                                 void *user_data)
{
    PrintBackend *proxy;
    cpdb_async_refresh_obj_t *r;

    if (f == NULL || backend == NULL)
    {
        logwarn("Invalid parameters: cpdbRefreshPrinterListAsync()\n");
        if (caller_cb)
            caller_cb(f, FALSE, user_data);
        return;
    }

    if ((proxy = g_hash_table_lookup(f->backend, backend)) == NULL)
    {
        logerror("Couldn't get %s proxy object\n", backend);
        if (caller_cb)
            caller_cb(f, FALSE, user_data);
        return;
    }

    r = g_new0(cpdb_async_refresh_obj_t, 1);
    r->f = f;
    r->caller_cb = caller_cb;
    r->user_data = user_data;
    r->backend = g_strdup(backend);

    print_backend_call_get_all_printers(proxy,
                                        NULL,
                                        (GAsyncReadyCallback) async_refresh_printers_cb,
                                        r);
}

// Helper function to add existing backends to a hash table
static void add_to_hash_table(gpointer key, gpointer value, gpointer user_data) {
    GHashTable *hash_table = (GHashTable *)user_data;
    g_hash_table_add(hash_table, key);
}

void cpdbActivateBackends(cpdb_frontend_obj_t *f) {
    int len, i;
    char *service_name, *backend_suffix;
    GDBusProxy *dbus_proxy;
    PrintBackend *backend_proxy;
    GVariantIter iter;
    GError *error = NULL;
    GVariant *service_names, *service_names_tuple;
    GHashTable *existing_backends;
    GHashTableIter hash_iter;
    gpointer key, value;
    const char * const name_lists[] = {
        "ListNames",
        "ListActivatableNames",
        NULL
    };

    // Create a hash table to track existing backends
    existing_backends = g_hash_table_new(g_str_hash, g_str_equal);
    g_hash_table_foreach(f->backend, add_to_hash_table, existing_backends);

    logdebug("Activating backends\n");
    dbus_proxy = g_dbus_proxy_new_sync(f->connection,
                                       G_DBUS_PROXY_FLAGS_NONE,
                                       NULL,
                                       "org.freedesktop.DBus",
                                       "/org/freedesktop/DBus",
                                       "org.freedesktop.DBus",
                                       NULL,
                                       &error);
    if (error) {
        logerror("Error getting dbus proxy: %s", error->message);
        g_error_free(error);
        g_hash_table_destroy(existing_backends);
        return;
    }

    for (i = 0; name_lists[i]; i++) {
        service_names_tuple = g_dbus_proxy_call_sync(dbus_proxy,
                                                     name_lists[i],
                                                     NULL,
                                                     G_DBUS_CALL_FLAGS_NONE,
                                                     -1,
                                                     NULL,
                                                     &error);
        if (error) {
            logerror("Couldn't get service names (%s): %s",
                     name_lists[i], error->message);
            g_error_free(error);
            continue;
        }

        service_names = g_variant_get_child_value(service_names_tuple, 0);

        len = strlen(CPDB_BACKEND_PREFIX);
        g_variant_iter_init(&iter, service_names);
        while (g_variant_iter_next(&iter, "s", &service_name)) {
            if (g_str_has_prefix(service_name, CPDB_BACKEND_PREFIX)) {
                backend_suffix = g_strdup(service_name + len);
                if (!g_hash_table_lookup(f->backend, backend_suffix)) {
                    loginfo("Found backend %s (%s)\n", backend_suffix,
                            i ? "Starting now" : "Already running");
                    backend_proxy = cpdbCreateBackend(f->connection, service_name);
                    if (backend_proxy) {
                        g_hash_table_insert(f->backend, strdup(backend_suffix), backend_proxy);
                        f->num_backends++;
                        if (!g_hash_table_contains(existing_backends, backend_suffix)) {
                            fetchPrinterListFromBackend(f, backend_suffix);
                        }
                    }
                }
                g_hash_table_remove(existing_backends, backend_suffix);
                g_free(backend_suffix);
            }
            g_free(service_name);
        }

        g_variant_unref(service_names);
        g_variant_unref(service_names_tuple);
    }

    // Remove backends that are no longer present
    g_hash_table_iter_init(&hash_iter, existing_backends);
    while (g_hash_table_iter_next(&hash_iter, &key, &value)) {
        loginfo("Removing backend %s\n", (char *)key);
        g_hash_table_remove(f->backend, key);
        f->num_backends--;
    }

    g_hash_table_destroy(existing_backends);
    g_object_unref(dbus_proxy);

    if (f->hide_remote) cpdbHideRemotePrinters(f);
    if (f->hide_temporary) cpdbHideTemporaryPrinters(f);
}

/* -------------------- asynchronous backend activation -------------------- */

typedef struct _cpdb_async_activate_obj cpdb_async_activate_obj_t;

typedef struct
{
    cpdb_async_activate_obj_t *a;
    char *service_name;
    char *backend_suffix;
    gboolean fetch_printers;
} cpdb_async_backend_obj_t;

struct _cpdb_async_activate_obj
{
    cpdb_frontend_obj_t *f;
    cpdb_async_frontend_callback caller_cb;
    void *user_data;

    GDBusProxy *dbus_proxy;
    /* Borrowed keys from f->backend, plus owned copies of the suffixes of the
     * backends whose proxy is still being created. */
    GHashTable *existing_backends;
    GHashTable *pending_backends;
    int name_list_index;
    /* pending_calls counts the proxy creations and printer fetches still
     * running, listing_done is set when both name lists have been processed,
     * and any_listing_ok records whether at least one of them could be read. */
    guint pending_calls;
    gboolean listing_done;
    gboolean any_listing_ok;
    int failures;
};

static const char * const activate_name_lists[] = {
    "ListNames",
    "ListActivatableNames",
    NULL
};

static void async_activate_list_next (cpdb_async_activate_obj_t *a);
static void async_activate_final_cb (cpdb_frontend_obj_t *f, int status,
                                     void *user_data);
static void async_activate_backend_proxy_cb (GObject *source,
                                             GAsyncResult *res,
                                             gpointer user_data);
static void async_activate_printers_cb (PrintBackend *proxy,
                                        GAsyncResult *res,
                                        gpointer user_data);

static void async_activate_finalize (cpdb_async_activate_obj_t *a)
{
    if (a->caller_cb)
        a->caller_cb(a->f, a->failures == 0, a->user_data);
    g_free(a);
}

static void async_activate_final_cb (cpdb_frontend_obj_t *f, int status,
                                     void *user_data)
{
    (void) f;
    (void) status;
    async_activate_finalize(user_data);
}

static void async_activate_hide_temporary_cb (cpdb_frontend_obj_t *f,
                                              int status, void *user_data)
{
    cpdb_async_activate_obj_t *a = user_data;

    if (f->hide_temporary)
        cpdbHideTemporaryPrintersAsync(f, async_activate_final_cb, a);
    else
        async_activate_final_cb(f, status, a);
}

static void async_activate_maybe_finish (cpdb_async_activate_obj_t *a)
{
    cpdb_frontend_obj_t *f = a->f;
    GHashTableIter iter;
    gpointer key, value;

    if (!a->listing_done || a->pending_calls > 0)
        return;

    /* Remove backends that are no longer present, but only when we actually
     * got a name list, otherwise a failing bus would wipe all backends. */
    if (a->any_listing_ok)
    {
        g_hash_table_iter_init(&iter, a->existing_backends);
        while (g_hash_table_iter_next(&iter, &key, &value))
        {
            loginfo("Removing backend %s\n", (char *) key);
            g_hash_table_remove(f->backend, key);
            f->num_backends--;
            g_hash_table_iter_remove(&iter);
        }
    }

    g_hash_table_destroy(a->existing_backends);
    g_hash_table_destroy(a->pending_backends);
    g_clear_object(&a->dbus_proxy);

    /* Use the async variants here too: the synchronous ones would block the
     * caller's main loop with one D-Bus call per backend. */
    if (f->hide_remote)
    {
        cpdbHideRemotePrintersAsync(f, async_activate_hide_temporary_cb, a);
        return;
    }
    if (f->hide_temporary)
    {
        cpdbHideTemporaryPrintersAsync(f, async_activate_final_cb, a);
        return;
    }

    async_activate_finalize(a);
}

static void async_activate_process_service (cpdb_async_activate_obj_t *a,
                                            const char *service_name)
{
    cpdb_frontend_obj_t *f = a->f;
    cpdb_async_backend_obj_t *b;
    size_t len = strlen(CPDB_BACKEND_PREFIX);
    char *backend_suffix;
    gboolean was_existing;

    if (!g_str_has_prefix(service_name, CPDB_BACKEND_PREFIX))
        return;

    backend_suffix = g_strdup(service_name + len);
    was_existing = g_hash_table_contains(a->existing_backends, backend_suffix);
    g_hash_table_remove(a->existing_backends, backend_suffix);

    /* The backend may already be set up, or still being set up after
     * having been found in the previous name list */
    if (g_hash_table_lookup(f->backend, backend_suffix) != NULL ||
        g_hash_table_contains(a->pending_backends, backend_suffix))
    {
        g_free(backend_suffix);
        return;
    }

    loginfo("Found backend %s (%s)\n", backend_suffix,
            a->name_list_index ? "Starting now" : "Already running");

    b = g_new0(cpdb_async_backend_obj_t, 1);
    b->a = a;
    b->service_name = g_strdup(service_name);
    b->backend_suffix = backend_suffix;
    b->fetch_printers = !was_existing;

    g_hash_table_add(a->pending_backends, g_strdup(backend_suffix));
    a->pending_calls++;

    print_backend_proxy_new(f->connection,
                            G_DBUS_PROXY_FLAGS_NONE,
                            service_name,
                            CPDB_BACKEND_OBJ_PATH,
                            NULL,
                            async_activate_backend_proxy_cb,
                            b);
}

static void async_activate_list_cb (GDBusProxy *proxy,
                                    GAsyncResult *res,
                                    gpointer user_data)
{
    cpdb_async_activate_obj_t *a = user_data;
    GError *error = NULL;
    GVariant *service_names_tuple, *service_names;
    GVariantIter iter;
    char *service_name;

    service_names_tuple = g_dbus_proxy_call_finish(proxy, res, &error);
    if (service_names_tuple == NULL)
    {
        logerror("Couldn't get service names (%s): %s\n",
                 activate_name_lists[a->name_list_index],
                 error ? error->message : "unknown error");
        g_clear_error(&error);
        a->failures++;
    }
    else
    {
        a->any_listing_ok = TRUE;
        service_names = g_variant_get_child_value(service_names_tuple, 0);
        g_variant_iter_init(&iter, service_names);
        while (g_variant_iter_next(&iter, "s", &service_name))
        {
            async_activate_process_service(a, service_name);
            g_free(service_name);
        }
        g_variant_unref(service_names);
        g_variant_unref(service_names_tuple);
    }

    a->name_list_index++;
    async_activate_list_next(a);
}

static void async_activate_list_next (cpdb_async_activate_obj_t *a)
{
    if (activate_name_lists[a->name_list_index] != NULL)
    {
        g_dbus_proxy_call(a->dbus_proxy,
                          activate_name_lists[a->name_list_index],
                          NULL,
                          G_DBUS_CALL_FLAGS_NONE,
                          -1,
                          NULL,
                          (GAsyncReadyCallback) async_activate_list_cb,
                          a);
        return;
    }

    a->listing_done = TRUE;
    async_activate_maybe_finish(a);
}

static void async_activate_dbus_proxy_cb (GObject *source,
                                          GAsyncResult *res,
                                          gpointer user_data)
{
    cpdb_async_activate_obj_t *a = user_data;
    GError *error = NULL;

    a->dbus_proxy = g_dbus_proxy_new_finish(res, &error);
    if (a->dbus_proxy == NULL)
    {
        logerror("Error getting dbus proxy: %s\n",
                 error ? error->message : "unknown error");
        g_clear_error(&error);
        a->failures++;
        a->listing_done = TRUE;
        async_activate_maybe_finish(a);
        return;
    }

    async_activate_list_next(a);
}

static void async_activate_backend_proxy_cb (GObject *source,
                                             GAsyncResult *res,
                                             gpointer user_data)
{
    cpdb_async_backend_obj_t *b = user_data;
    cpdb_async_activate_obj_t *a = b->a;
    cpdb_frontend_obj_t *f = a->f;
    GError *error = NULL;
    PrintBackend *proxy;

    proxy = print_backend_proxy_new_finish(res, &error);
    g_hash_table_remove(a->pending_backends, b->backend_suffix);

    if (proxy == NULL)
    {
        logerror("Error creating backend proxy for %s : %s\n",
                 b->service_name,
                 error ? error->message : "unknown error");
        g_clear_error(&error);
        a->pending_calls--;
        g_free(b->service_name);
        g_free(b->backend_suffix);
        g_free(b);
        async_activate_maybe_finish(a);
        return;
    }

    g_hash_table_insert(f->backend, g_strdup(b->backend_suffix), proxy);
    f->num_backends++;

    if (b->fetch_printers)
    {
        print_backend_call_get_all_printers(proxy,
                                            NULL,
                                            (GAsyncReadyCallback) async_activate_printers_cb,
                                            b);
        return;
    }

    a->pending_calls--;
    g_free(b->service_name);
    g_free(b->backend_suffix);
    g_free(b);
    async_activate_maybe_finish(a);
}

static void async_activate_printers_cb (PrintBackend *proxy,
                                        GAsyncResult *res,
                                        gpointer user_data)
{
    cpdb_async_backend_obj_t *b = user_data;
    cpdb_async_activate_obj_t *a = b->a;
    GError *error = NULL;
    GVariant *printers;
    int num_printers;

    if (!print_backend_call_get_all_printers_finish(proxy, &num_printers,
                                                    &printers, res, &error))
    {
        logerror("Error getting %s printer list : %s\n",
                 b->backend_suffix,
                 error ? error->message : "unknown error");
        g_clear_error(&error);
    }
    else
    {
        logdebug("Fetched %d printers from backend %s\n",
                 num_printers, b->backend_suffix);
        ingest_printer_list(a->f, printers);
        g_variant_unref(printers);
    }

    a->pending_calls--;
    g_free(b->service_name);
    g_free(b->backend_suffix);
    g_free(b);
    async_activate_maybe_finish(a);
}

void cpdbActivateBackendsAsync(cpdb_frontend_obj_t *f,
                               cpdb_async_frontend_callback caller_cb,
                               void *user_data)
{
    cpdb_async_activate_obj_t *a;

    if (f == NULL || f->connection == NULL)
    {
        logwarn("Invalid parameters: cpdbActivateBackendsAsync()\n");
        if (caller_cb)
            caller_cb(f, FALSE, user_data);
        return;
    }

    a = g_new0(cpdb_async_activate_obj_t, 1);
    a->f = f;
    a->caller_cb = caller_cb;
    a->user_data = user_data;
    a->existing_backends = g_hash_table_new(g_str_hash, g_str_equal);
    a->pending_backends = g_hash_table_new_full(g_str_hash, g_str_equal,
                                               g_free, NULL);
    g_hash_table_foreach(f->backend, add_to_hash_table, a->existing_backends);

    logdebug("Activating backends asynchronously\n");
    g_dbus_proxy_new(f->connection,
                     G_DBUS_PROXY_FLAGS_NONE,
                     NULL,
                     "org.freedesktop.DBus",
                     "/org/freedesktop/DBus",
                     "org.freedesktop.DBus",
                     NULL,
                     async_activate_dbus_proxy_cb,
                     a);
}

gpointer background_thread(gpointer user_data) {
    cpdb_frontend_obj_t *f = (cpdb_frontend_obj_t *)user_data;
    while (1) {
        for (int i = 0; i < 50; i ++) {
            if (f->stop_flag) break;
            usleep(100000);
        }
        if (f->stop_flag) break;
        cpdbActivateBackends(f);
    }
    return NULL;
}

// Start the background thread
void cpdbStartBackendListRefreshing(cpdb_frontend_obj_t *f) {
    f->stop_flag = FALSE;
    f->background_thread = g_thread_new("background_thread", background_thread, f);
}

// Stop the background thread
void cpdbStopBackendListRefreshing(cpdb_frontend_obj_t *f) {
    f->stop_flag = TRUE;
    g_thread_join(f->background_thread);
}

cpdb_frontend_obj_t *cpdbStartListingPrinters(cpdb_printer_callback printer_cb){
    cpdbInit();
    cpdb_frontend_obj_t *f = cpdbGetNewFrontendObj(printer_cb);
    cpdbConnectToDBus(f);
    cpdbStartBackendListRefreshing(f); // Start bg task to check for backends coming/going
    return f;
}

void cpdbStopListingPrinters(cpdb_frontend_obj_t *f){
    cpdbStopBackendListRefreshing(f); // Stop bg task
    cpdbDeleteFrontendObj(f);
}

PrintBackend *cpdbCreateBackend(GDBusConnection *connection,
                                const char *service_name)
{
    PrintBackend *proxy;
    GError *error = NULL;

    proxy = print_backend_proxy_new_sync(connection,
                                         0,
                                         service_name,
                                         CPDB_BACKEND_OBJ_PATH,
                                         NULL,
                                         &error);
    if (error)
    {
        logerror("Error creating backend proxy for %s : %s\n",
                    service_name, error->message);
        g_error_free(error);
        return NULL;
    }
    return proxy;
}

void cpdbIgnoreLastSavedSettings(cpdb_frontend_obj_t *f)
{
    loginfo("Ignoring previous settings\n");
    cpdbDeleteSettings(f->last_saved_settings);
    f->last_saved_settings = cpdbGetNewSettings();
}

gboolean cpdbAddPrinter(cpdb_frontend_obj_t *f, 
                        cpdb_printer_obj_t *p)
{
    p->backend_proxy = g_hash_table_lookup(f->backend, p->backend_name);
    if (p->backend_proxy == NULL)
    {
        logerror("Couldn't add printer %s : Backend doesn't exist %s\n",
                    p->id, p->backend_name);
        return FALSE;
    }
    g_object_ref(p->backend_proxy);

    loginfo("Adding printer %s %s\n", p->id, p->backend_name);
    cpdbDebugPrinter(p);
    g_hash_table_insert(f->printer, cpdbConcatSep(p->id, p->backend_name), p);
    f->num_printers++;

    return TRUE;
}

cpdb_printer_obj_t *cpdbRemovePrinter(cpdb_frontend_obj_t *f,
                                      const char *printer_id,
                                      const char *backend_name)
{
    char *key;
    gpointer stored_key;
    cpdb_printer_obj_t *p = NULL;

    loginfo("Removing printer %s %s\n", printer_id, backend_name);
    key = cpdbConcatSep(printer_id, backend_name);
    if (g_hash_table_steal_extended(f->printer, key, &stored_key, (gpointer *)&p))
    {
        free(stored_key);
        f->num_printers--;
    }
    else
    {
        logwarn("Printer %s %s not found\n", printer_id, backend_name);
    }
    
    free(key);
    return p;
}

void cpdbPrintBasicOptions(const cpdb_printer_obj_t *p)
{
    printf("-------------------------\n");
    printf("Printer %s\n", p->id);
    printf("name: %s\n", p->name);
    printf("location: %s\n", p->location);
    printf("info: %s\n", p->info);
    printf("make and model: %s\n", p->make_and_model);
    printf("accepting jobs? %s\n", (p->accepting_jobs ? "yes" : "no"));
    printf("state: %s\n", p->state);
    printf("backend: %s\n", p->backend_name);
    printf("-------------------------\n\n");
}

void getAllPrintersLookup(gpointer key, gpointer value, gpointer user_data){
    PrintBackend *proxy = value;
    GError *error = NULL; 
    
    int num_printers;
    GVariantIter iter;
    GVariant *printers, *printer;
    cpdb_printer_obj_t *p;

    print_backend_call_get_filtered_printer_list_sync (proxy, &num_printers,
                                                &printers, NULL, &error);
    if (error)
    {
        logerror("Error getting printer list : %s\n", error->message);
        g_error_free(error);
        return;
    }
    g_variant_iter_init(&iter, printers);
    while (g_variant_iter_loop(&iter, "(v)", &printer))
    {
        p = cpdbGetNewPrinterObj();
        cpdbFillBasicOptions(p, printer);
        cpdbPrintBasicOptions(p);
        cpdbDeletePrinterObj(p);
    }
}

void cpdbGetAllPrinters(cpdb_frontend_obj_t *f)
{
    loginfo("Fetching all printers\n");
    g_hash_table_foreach(f->backend, getAllPrintersLookup, NULL);    
}

void hideRemoteLookup(gpointer key, gpointer value, gpointer user_data){
    PrintBackend *proxy = value;
    GError *error = NULL; 
    print_backend_call_show_remote_printers_sync(proxy, false, NULL,
                                       &error);
}

void cpdbHideRemotePrinters(cpdb_frontend_obj_t *f)
{
    loginfo("Hiding remote printers\n");
    g_hash_table_foreach(f->backend, hideRemoteLookup, NULL);
    
}

void showRemoteLookup(gpointer key, gpointer value, gpointer user_data){
    PrintBackend *proxy = value;
    GError *error = NULL; 
    print_backend_call_show_remote_printers_sync(proxy, true, NULL,
                                       &error);
}

void cpdbUnhideRemotePrinters(cpdb_frontend_obj_t *f)
{
    loginfo("Unhiding remote printers\n");
    g_hash_table_foreach(f->backend, showRemoteLookup, NULL);
    
}

void hideTemporaryLookup(gpointer key, gpointer value, gpointer user_data){
    PrintBackend *proxy = value;
    GError *error = NULL; 
    print_backend_call_show_temporary_printers_sync(proxy, false, NULL,
                                       &error);
}

void cpdbHideTemporaryPrinters(cpdb_frontend_obj_t *f)
{
    loginfo("Hiding temporary printers\n");
    g_hash_table_foreach(f->backend, hideTemporaryLookup, NULL);
    
}

void showTemporaryLookup(gpointer key, gpointer value, gpointer user_data){
    PrintBackend *proxy = value;
    GError *error = NULL; 
    print_backend_call_show_temporary_printers_sync(proxy, true, NULL,
                                       &error);
}

void cpdbUnhideTemporaryPrinters(cpdb_frontend_obj_t *f)
{
    loginfo("Unhiding temporary printers\n");
    g_hash_table_foreach(f->backend, showTemporaryLookup, NULL);
    
}

typedef struct
{
    cpdb_frontend_obj_t *f;
    cpdb_async_frontend_callback caller_cb;
    void *user_data;
    gboolean (*finish)(PrintBackend *, GAsyncResult *, GError **);
    guint pending;
    int failures;
} cpdb_async_show_obj_t;

static void async_show_maybe_finish(cpdb_async_show_obj_t *a)
{
    if (a->pending > 0)
        return;

    if (a->caller_cb)
        a->caller_cb(a->f, a->failures == 0, a->user_data);
    g_free(a);
}

static void async_show_cb(PrintBackend *proxy, GAsyncResult *res, gpointer user_data)
{
    cpdb_async_show_obj_t *a = user_data;
    GError *error = NULL;

    if (!a->finish(proxy, res, &error))
    {
        logerror("Error changing printer visibility : %s\n",
                 error ? error->message : "unknown error");
        g_clear_error(&error);
        a->failures++;
    }

    a->pending--;
    async_show_maybe_finish(a);
}

static void show_printers_async(cpdb_frontend_obj_t *f,
                                  gboolean remote,
                                  gboolean visible,
                                  cpdb_async_frontend_callback caller_cb,
                                  void *user_data)
{
    cpdb_async_show_obj_t *a;
    GHashTableIter iter;
    gpointer key, value;

    if (f == NULL)
    {
        logwarn("Invalid parameters: async printer visibility function\n");
        if (caller_cb)
            caller_cb(f, FALSE, user_data);
        return;
    }

    a = g_new0(cpdb_async_show_obj_t, 1);
    a->f = f;
    a->caller_cb = caller_cb;
    a->user_data = user_data;
    a->pending = g_hash_table_size(f->backend); // one D-Bus call per backend

    if (a->pending == 0)
    {
        async_show_maybe_finish(a);
        return;
    }

    g_hash_table_iter_init(&iter, f->backend);
    if (remote)
    {
        a->finish = print_backend_call_show_remote_printers_finish;
        while (g_hash_table_iter_next(&iter, &key, &value))
            print_backend_call_show_remote_printers(value, visible, NULL,
                                                    (GAsyncReadyCallback) async_show_cb,
                                                    a);
    }
    else
    {
        a->finish = print_backend_call_show_temporary_printers_finish;
        while (g_hash_table_iter_next(&iter, &key, &value))
            print_backend_call_show_temporary_printers(value, visible, NULL,
                                                       (GAsyncReadyCallback) async_show_cb,
                                                       a);
    }
}

void cpdbHideRemotePrintersAsync(cpdb_frontend_obj_t *f,
                                 cpdb_async_frontend_callback caller_cb,
                                 void *user_data)
{
    loginfo("Hiding remote printers\n");
    show_printers_async(f, TRUE, FALSE, caller_cb, user_data);
}

void cpdbUnhideRemotePrintersAsync(cpdb_frontend_obj_t *f,
                                   cpdb_async_frontend_callback caller_cb,
                                   void *user_data)
{
    loginfo("Unhiding remote printers\n");
    show_printers_async(f, TRUE, TRUE, caller_cb, user_data);
}

void cpdbHideTemporaryPrintersAsync(cpdb_frontend_obj_t *f,
                                    cpdb_async_frontend_callback caller_cb,
                                    void *user_data)
{
    loginfo("Hiding temporary printers\n");
    show_printers_async(f, FALSE, FALSE, caller_cb, user_data);
}

void cpdbUnhideTemporaryPrintersAsync(cpdb_frontend_obj_t *f,
                                      cpdb_async_frontend_callback caller_cb,
                                      void *user_data)
{
    loginfo("Unhiding temporary printers\n");
    show_printers_async(f, FALSE, TRUE, caller_cb, user_data);
}

cpdb_printer_obj_t *cpdbFindPrinterObj(cpdb_frontend_obj_t *f,
                                       const char *printer_id,
                                       const char *backend_name)
{
    char *hashtable_key;
    cpdb_printer_obj_t *p;

    if (printer_id == NULL || backend_name == NULL)
    {
        logwarn("Invalid parameters: cpdbFindPrinterObj()\n");
        return NULL;
    }

    hashtable_key = cpdbConcatSep(printer_id, backend_name);
    p = g_hash_table_lookup(f->printer, hashtable_key);
    if (p == NULL)
    {
        logwarn("Couldn't find printer %s %s : Doesn't exist\n",
                printer_id, backend_name);
    }

    free(hashtable_key);
    return p;
}

cpdb_printer_obj_t *cpdbGetDefaultPrinterForBackend(cpdb_frontend_obj_t *f,
                                                    const char *backend_name)
{
    char *def = NULL;
    char *service_name;
    GError *error = NULL;
    PrintBackend *proxy;
    cpdb_printer_obj_t *p = NULL;
    
    proxy = g_hash_table_lookup(f->backend, backend_name);
    if (proxy == NULL)
    {
        logwarn("Couldn't find backend proxy for %s\n", backend_name);
        service_name = g_strconcat(CPDB_BACKEND_PREFIX, backend_name, NULL);
        proxy = cpdbCreateBackend(f->connection, service_name);
        free(service_name);
        if (proxy == NULL)
        {
            logerror("Error getting default printer for backend : Couldn't get backend proxy\n");
            return NULL;
        }
    }

    print_backend_call_get_default_printer_sync(proxy, &def, NULL, &error);
    if (error)
    {
        logerror("Error getting default printer for backend %s : %s\n",
                 backend_name, error->message);
        g_error_free(error);
        return NULL;
    }
    
    p = cpdbFindPrinterObj(f, def, backend_name);
    g_free(def);
    if (p)
        logdebug("Obtained default printer %s for backend %s\n", p->id, backend_name);
    return p;
}

GList *cpdbLoadDefaultPrinters(const char *path)
{
    FILE *fp;
    char buf[CPDB_BSIZE];
    GList *printers = NULL;

    if ((fp = fopen(path, "r")) == NULL)
    {
        logwarn("Error loading default printers : Couldn't open %s for reading\n",
                path);
        return NULL;
    }

    while (fgets(buf, sizeof(buf), fp) != NULL)
    {
        buf[strcspn(buf, "\r\n")] = 0;
        printers = g_list_prepend(printers, g_strdup(buf));
    }
    printers = g_list_reverse(printers);
    logdebug("Loaded default printers from %s\n", path);

    fclose(fp);
    return printers;
}

cpdb_printer_obj_t *cpdbGetDefaultPrinter(cpdb_frontend_obj_t *f)
{   
    gpointer key, value;
    GHashTableIter iter;
    char *conf_dir, *path, *printer_id, *backend_name;
    cpdb_printer_obj_t *default_printer = NULL;
    GList *printer, *printers = NULL;

    if (f->num_printers == 0 || f->num_backends == 0)
    {
        logwarn("Couldn't get default printer : No printers found\n");
        return NULL;
    }
    
    /** Find a default printer from user config first,
     *  before trying system wide config **/
    conf_dir = cpdbGetUserConfDir();
    if (conf_dir)
    {
        path = cpdbConcatPath(conf_dir, CPDB_DEFAULT_PRINTERS_FILE);
        printers = g_list_concat(printers, cpdbLoadDefaultPrinters(path));
        free(path);
        free(conf_dir);
    }
    conf_dir = cpdbGetSysConfDir();
    if (conf_dir)
    {
        path = cpdbConcatPath(conf_dir, CPDB_DEFAULT_PRINTERS_FILE);
        printers = g_list_concat(printers, cpdbLoadDefaultPrinters(path));
        free(path);
        free(conf_dir);
    }
    
    for (printer = printers; printer != NULL; printer = printer->next)
    {
        printer_id = strtok(printer->data, "#"); 
        backend_name = strtok(NULL, "\n");

        default_printer = cpdbFindPrinterObj(f, printer_id, backend_name);
        if (default_printer)
        {
            g_list_free_full(printers, free);
            goto found;
        }
    }
    if (printers)
        g_list_free_full(printers, free);

    logdebug("Couldn't find a valid default printer from config files\n");

    /**  Fallback to default CUPS printer if CUPS backend exists **/
    default_printer = cpdbGetDefaultPrinterForBackend(f, "CUPS");
    if (default_printer)
        goto found;
    logdebug("Couldn't find a valid default CUPS printer\n");
    
    /** Fallback to default FILE printer if FILE backend exists **/
    default_printer = cpdbGetDefaultPrinterForBackend(f, "FILE");
    if (default_printer)
        goto found;
    logdebug("Couldn't find a valid default FILE printer\n");
    
    /** Fallback to the default printer of first backend found **/
    g_hash_table_iter_init(&iter, f->backend);
    g_hash_table_iter_next(&iter, &key, &value);

    backend_name = (char *) key;
    default_printer = cpdbGetDefaultPrinterForBackend(f, backend_name);
    if (default_printer)
        goto found;
    logdebug("Couldn't find a valid default %s printer\n", backend_name);
    
    /** Fallback to first printer found **/
    g_hash_table_iter_init(&iter, f->printer);
    g_hash_table_iter_next(&iter, &key, &value);
    default_printer = (cpdb_printer_obj_t *) value;
    if (!default_printer)
    {
        logerror("Couldn't find a valid printer\n");
        return NULL;
    }

found:
    logdebug("Found default printer %s %s\n",
                default_printer->id, default_printer->backend_name);
    return default_printer;
}

int cpdbSetDefaultPrinter(const char *path,
                          cpdb_printer_obj_t *p)
{
    FILE *fp;
    char *printer_data;
    GList *printer, *next, *printers;
    
    printers = cpdbLoadDefaultPrinters(path);
    printer_data = cpdbConcatSep(p->id, p->backend_name);
    
    if ((fp = fopen(path, "w")) == NULL)
    {
        logerror("Error setting default printer : Couldn't open %s for writing\n",
                    path);
        return 0;
    }

    /* Delete duplicate entries */
    printer = printers;
    while (printer != NULL)
    {
        next = printer->next;
        if (strcmp(printer->data, printer_data) == 0)
        {
            free(printer->data);
            printers = g_list_delete_link(printers, printer);
        }

        printer = next;
    }

    printers = g_list_prepend(printers, printer_data);
    for (printer = printers; printer != NULL; printer = printer->next)
    {
        fprintf(fp, "%s\n", (char *)printer->data);
    }
    g_list_free_full(printers, free);
    loginfo("Saved default printers to %s", path);

    fclose(fp);
    return 1;
}

int cpdbSetUserDefaultPrinter(cpdb_printer_obj_t *p)
{
    int ret;
    char *conf_dir, *path;

    if ((conf_dir = cpdbGetUserConfDir()) == NULL)
    {
        logerror("Error setting default printer : Couldn't get system config dir\n");
        return 0;
    }
    path = cpdbConcatPath(conf_dir, CPDB_DEFAULT_PRINTERS_FILE);
    ret = cpdbSetDefaultPrinter(path, p);

    free(path);
    free(conf_dir);
    return ret;
}

int cpdbSetSystemDefaultPrinter(cpdb_printer_obj_t *p)
{
    int ret;
    char *conf_dir, *path;

    if ((conf_dir = cpdbGetSysConfDir()) == NULL)
    {
        logerror("Error setting default printer : Couldn't get system config dir\n");
        return 0;
    }
    path = cpdbConcatPath(conf_dir, CPDB_DEFAULT_PRINTERS_FILE);
    ret = cpdbSetDefaultPrinter(path, p);

    free(path);
    free(conf_dir);
    return ret;
}
/**
________________________________________________ cpdb_printer_obj_t __________________________________________
**/

cpdb_printer_obj_t *cpdbGetNewPrinterObj()
{
    cpdb_printer_obj_t *p = g_new0 (cpdb_printer_obj_t, 1);
    p->options = NULL;
    p->settings = cpdbGetNewSettings();
    return p;
}

static void cpdbDeleteTranslations(cpdb_printer_obj_t *p)
{
    g_free(p->locale);
    if (p->translations)
        g_hash_table_destroy(p->translations);

    p->locale = NULL;
    p->translations = NULL;
}

void cpdbDeletePrinterObj(cpdb_printer_obj_t *p)
{
    if (p == NULL)
        return;
    
    logdebug("Deleting printer object %s\n", p->id);

    g_free(p->backend_name);
    g_free(p->id);
    g_free(p->name);
    g_free(p->location);
    g_free(p->info);
    g_free(p->state);
    g_free(p->make_and_model);

    if (p->backend_proxy)
        g_object_unref(p->backend_proxy);
    if (p->options)
        cpdbDeleteOptions(p->options);
    if (p->settings)
        cpdbDeleteSettings(p->settings);
    cpdbDeleteTranslations(p);
    
    free(p);
}

void cpdbFillBasicOptions(cpdb_printer_obj_t *p,
                          GVariant *gv)
{
    g_variant_get(gv, CPDB_PRINTER_ADDED_ARGS,
                  &(p->id),
                  &(p->name),
                  &(p->info),
                  &(p->location),
                  &(p->make_and_model),
                  &(p->accepting_jobs),
                  &(p->state),
                  &(p->backend_name));
}

void cpdbDebugPrinter(const cpdb_printer_obj_t *p)
{
    logdebug("-------------------------\n");
    logdebug("Printer %s\n", p->id);
    logdebug("name: %s\n", p->name);
    logdebug("location: %s\n", p->location);
    logdebug("info: %s\n", p->info);
    logdebug("make and model: %s\n", p->make_and_model);
    logdebug("accepting jobs? %s\n", (p->accepting_jobs ? "yes" : "no"));
    logdebug("state: %s\n", p->state);
    logdebug("backend: %s\n", p->backend_name);
    logdebug("-------------------------\n\n");
}

gboolean cpdbIsAcceptingJobs(cpdb_printer_obj_t *p)
{
    GError *error = NULL;
    
    print_backend_call_is_accepting_jobs_sync(p->backend_proxy,
                                              p->id,
                                              &p->accepting_jobs,
                                              NULL,
                                              &error);
    if (error)
    {
        logerror("Error getting accepting_jobs status for %s %s : %s\n",
                    p->id, p->backend_name, error->message);
        g_error_free(error);
        return FALSE;
    }

    logdebug("Obtained accepting_jobs=%d; for %s %s\n", 
                p->accepting_jobs, p->id, p->backend_name);
    return p->accepting_jobs;
}

char *cpdbGetState(cpdb_printer_obj_t *p)
{
    GError *error = NULL;
    
    print_backend_call_get_printer_state_sync(p->backend_proxy,
                                              p->id,
                                              &p->state,
                                              NULL,
                                              &error);
    if (error)
    {
        logerror("Error getting printer state for %s %s : %s\n",
                    p->id, p->backend_name, error->message);
        g_error_free(error);
        return NULL;
    }

    logdebug("Obtained state=%s; for %s %s\n", 
                p->state, p->id, p->backend_name);
    return p->state;
}

typedef struct
{
    cpdb_printer_obj_t *p;
    cpdb_async_callback caller_cb;
    void *user_data;
} cpdb_async_printer_obj_t;

static void async_is_accepting_jobs_cb(PrintBackend *proxy,
                                      GAsyncResult *res,
                                      gpointer user_data)
{
    cpdb_async_printer_obj_t *a = user_data;
    cpdb_printer_obj_t *p = a->p;
    GError *error = NULL;
    gboolean accepting = FALSE;

    if (!print_backend_call_is_accepting_jobs_finish(proxy, &accepting, res, &error))
    {
        logerror("Error getting accepting_jobs status for %s %s : %s\n",
                 p->id, p->backend_name,
                 error ? error->message : "unknown error");
        g_clear_error(&error);
        if (a->caller_cb)
            a->caller_cb(p, FALSE, a->user_data);
    }
    else
    {
        p->accepting_jobs = accepting;
        logdebug("Obtained accepting_jobs=%d; for %s %s\n",
                 p->accepting_jobs, p->id, p->backend_name);
        if (a->caller_cb)
            a->caller_cb(p, TRUE, a->user_data);
    }

    g_free(a);
}

void cpdbIsAcceptingJobsAsync(cpdb_printer_obj_t *p,
                              cpdb_async_callback caller_cb,
                              void *user_data)
{
    cpdb_async_printer_obj_t *a;

    if (p == NULL || p->backend_proxy == NULL)
    {
        logwarn("Invalid parameters: cpdbIsAcceptingJobsAsync()\n");
        if (caller_cb)
            caller_cb(p, FALSE, user_data);
        return;
    }

    a = g_new0(cpdb_async_printer_obj_t, 1);
    a->p = p;
    a->caller_cb = caller_cb;
    a->user_data = user_data;

    print_backend_call_is_accepting_jobs(p->backend_proxy,
                                         p->id,
                                         NULL,
                                         (GAsyncReadyCallback) async_is_accepting_jobs_cb,
                                         a);
}

static void async_get_state_cb(PrintBackend *proxy,
                               GAsyncResult *res,
                               gpointer user_data)
{
    cpdb_async_printer_obj_t *a = user_data;
    cpdb_printer_obj_t *p = a->p;
    GError *error = NULL;
    char *state = NULL;

    if (!print_backend_call_get_printer_state_finish(proxy, &state, res, &error))
    {
        logerror("Error getting printer state for %s %s : %s\n",
                 p->id, p->backend_name,
                 error ? error->message : "unknown error");
        g_clear_error(&error);
        if (a->caller_cb)
            a->caller_cb(p, FALSE, a->user_data);
    }
    else
    {
        g_free(p->state);
        p->state = state;
        logdebug("Obtained state=%s; for %s %s\n",
                 p->state, p->id, p->backend_name);
        if (a->caller_cb)
            a->caller_cb(p, TRUE, a->user_data);
    }

    g_free(a);
}

void cpdbGetStateAsync(cpdb_printer_obj_t *p,
                       cpdb_async_callback caller_cb,
                       void *user_data)
{
    cpdb_async_printer_obj_t *a;

    if (p == NULL || p->backend_proxy == NULL)
    {
        logwarn("Invalid parameters: cpdbGetStateAsync()\n");
        if (caller_cb)
            caller_cb(p, FALSE, user_data);
        return;
    }

    a = g_new0(cpdb_async_printer_obj_t, 1);
    a->p = p;
    a->caller_cb = caller_cb;
    a->user_data = user_data;

    print_backend_call_get_printer_state(p->backend_proxy,
                                         p->id,
                                         NULL,
                                         (GAsyncReadyCallback) async_get_state_cb,
                                         a);
}

cpdb_options_t *cpdbGetAllOptions(cpdb_printer_obj_t *p)
{
    if (p == NULL) 
    {
        logwarn("Invalid params: cpdbGetAllOptions()\n");
        return NULL;
    }

    /** 
     * If the options were previously queried, 
     * return them, instead of querying again.
    */
    if (p->options)
        return p->options;

    GError *error = NULL;
    int num_options, num_media;
    GVariant *var, *media_var;
    print_backend_call_get_all_options_sync(p->backend_proxy,
                                            p->id,
                                            &num_options,
                                            &var,
                                            &num_media,
                                            &media_var,
                                            NULL,
                                            &error);
    if (error)
    {
        logerror("Error getting printer options for %s %s : %s\n",
                    p->id, p->backend_name, error->message);
        g_error_free(error);
        return NULL;
    }

    loginfo("Obtained %d options and %d media for %s %s\n",
            num_options, num_media, p->id, p->backend_name);
    p->options = cpdbGetNewOptions();
    unpack_options(num_options, var, num_media, media_var, p->options);
    return p->options;
}

cpdb_capabilities_t *cpdbGetAllCapabilities(cpdb_printer_obj_t *p,
                                            const char *locale)
{
    if (p == NULL)
    {
        logwarn("Invalid params: cpdbGetAllCapabilities()\n");
        return NULL;
    }

    const char *lang = locale ? locale : "";
    GError *error = NULL;
    int num_capabilities, num_media;
    GVariant *var, *media_var;
    print_backend_call_get_all_capabilities_sync(p->backend_proxy,
                                                 p->id,
                                                 lang,
                                                 &num_capabilities,
                                                 &var,
                                                 &num_media,
                                                 &media_var,
                                                 NULL,
                                                 &error);
    if (error)
    {
        if (g_error_matches(error, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_METHOD))
        {
            loginfo("cpdbGetAllCapabilities: backend %s does not support GetAllCapabilities "
                    "(%s) — falling back to GetAllOptions\n",
                    p->backend_name, error->message);
            g_error_free(error);
            cpdb_options_t *opts = cpdbGetAllOptions(p);
            if (!opts)
            {
                logerror("cpdbGetAllCapabilities: fallback GetAllOptions also failed for %s %s\n",
                         p->id, p->backend_name);
                return NULL;
            }
            return options_to_capabilities(opts);
        }
        logerror("Error getting printer capabilities for %s %s : %s\n",
                    p->id, p->backend_name, error->message);
        g_error_free(error);
        return NULL;
    }

    loginfo("Obtained %d capabilities and %d media for %s %s\n",
            num_capabilities, num_media, p->id, p->backend_name);
    cpdb_capabilities_t *caps = cpdbGetNewCapabilities();
    unpack_capabilities(num_capabilities, var, num_media, media_var, caps);

    /*
     * 3-way merge (locale / base language / English) with per-field
     * translation-quality tagging.  The skipped queries mirror the ladder
     * of the cpdbGet[...]TranslationWithQuality() functions: the
     * base-language query is skipped when the locale has no region, and
     * the English query is skipped when the locale already is en or en_xx.
     */
    cpdb_capabilities_t *base_caps = NULL;
    cpdb_capabilities_t *en_caps = NULL;
    char *base_lang = lang_base(lang);

    if (strcmp(lang, CPDB_FALLBACK_LOCALE) != 0)
    {
        if (base_lang != NULL)
            base_caps = fetch_capabilities(p, base_lang);
        if (base_lang == NULL || strcmp(base_lang, CPDB_FALLBACK_LOCALE) != 0)
            en_caps = fetch_capabilities(p, CPDB_FALLBACK_LOCALE);
    }

    cpdbMergeTranslationTiers(caps, base_caps, en_caps);

    /* Media sizes have no quality field; keep English as fallback */
    if (en_caps)
    {
        GHashTableIter media_iter;
        gpointer media_key, media_ptr;
        g_hash_table_iter_init(&media_iter, caps->media);
        while (g_hash_table_iter_next(&media_iter, &media_key, &media_ptr))
        {
            cpdb_capability_media_t *m = (cpdb_capability_media_t *)media_ptr;
            cpdb_capability_media_t *en_m = g_hash_table_lookup(en_caps->media, m->name);
            if (!en_m)
                continue;
            if (m->human_readable_name
                && strcmp(m->human_readable_name, m->name) == 0
                && en_m->human_readable_name
                && strcmp(en_m->human_readable_name, m->name) != 0)
            {
                g_free(m->human_readable_name);
                m->human_readable_name = g_strdup(en_m->human_readable_name);
            }
        }
    }

    g_free(base_lang);
    cpdbDeleteCapabilities(en_caps);
    cpdbDeleteCapabilities(base_caps);
    return caps;
}

static cpdb_capabilities_t *fetch_capabilities(cpdb_printer_obj_t *p,
                                                  const char *locale)
{
    GError *error = NULL;
    int num_capabilities, num_media;
    GVariant *var, *media_var;
    cpdb_capabilities_t *caps;

    print_backend_call_get_all_capabilities_sync(p->backend_proxy,
                                                 p->id,
                                                 locale,
                                                 &num_capabilities,
                                                 &var,
                                                 &num_media,
                                                 &media_var,
                                                 NULL,
                                                 &error);
    if (error)
    {
        logdebug("Could not fetch additional capabilities in %s for %s %s : %s\n",
                 locale, p->id, p->backend_name, error->message);
        g_error_free(error);
        return NULL;
    }
    caps = cpdbGetNewCapabilities();
    unpack_capabilities(num_capabilities, var, num_media, media_var, caps);
    return caps;
}

static void cpdbMergeTranslationTiers(cpdb_capabilities_t *caps,
                                      cpdb_capabilities_t *base_caps,
                                      cpdb_capabilities_t *en_caps)
{
    GHashTableIter iter;
    gpointer key, cap_ptr;

    g_hash_table_iter_init(&iter, caps->table);
    while (g_hash_table_iter_next(&iter, &key, &cap_ptr))
    {
        cpdb_capability_t *cap = (cpdb_capability_t *)cap_ptr;
        cpdb_capability_t *base_cap = NULL;
        cpdb_capability_t *en_cap = NULL;

        if (base_caps)
            base_cap = g_hash_table_lookup(base_caps->table, cap->option_name);
        if (en_caps)
            en_cap = g_hash_table_lookup(en_caps->table, cap->option_name);

        /* option name */
        if (cpdbTrUsable(cap->human_readable_name, cap->option_name))
            cap->name_quality = CPDB_TR_EXACT;
        else if (base_cap && cpdbTrUsable(base_cap->human_readable_name,
                                          cap->option_name))
        {
            g_free(cap->human_readable_name);
            cap->human_readable_name = g_strdup(base_cap->human_readable_name);
            cap->name_quality = CPDB_TR_LANG;
        }
        else if (en_cap && cpdbTrUsable(en_cap->human_readable_name,
                                        cap->option_name))
        {
            g_free(cap->human_readable_name);
            cap->human_readable_name = g_strdup(en_cap->human_readable_name);
            cap->name_quality = CPDB_TR_FALLBACK_EN;
        }
        else
            cap->name_quality = CPDB_TR_NONE;

        /* option group */
        if (cap->group_name && cpdbTrUsable(cap->human_readable_group,
                                            cap->group_name))
            cap->group_quality = CPDB_TR_EXACT;
        else if (cap->group_name && base_cap &&
                 cpdbTrUsable(base_cap->human_readable_group, cap->group_name))
        {
            g_free(cap->human_readable_group);
            cap->human_readable_group = g_strdup(base_cap->human_readable_group);
            cap->group_quality = CPDB_TR_LANG;
        }
        else if (cap->group_name && en_cap &&
                 cpdbTrUsable(en_cap->human_readable_group, cap->group_name))
        {
            g_free(cap->human_readable_group);
            cap->human_readable_group = g_strdup(en_cap->human_readable_group);
            cap->group_quality = CPDB_TR_FALLBACK_EN;
        }
        else
            cap->group_quality = CPDB_TR_NONE;

        /* option choices */
        for (int j = 0; j < cap->num_supported; j++)
        {
            const char *choice_raw = cap->supported_values[j];
            if (choice_raw == NULL)
            {
                cap->choice_qualities[j] = CPDB_TR_NONE;
                continue;
            }
            if (cpdbTrUsable(cap->human_readable_choices[j], choice_raw))
                cap->choice_qualities[j] = CPDB_TR_EXACT;
            else if (base_cap && j < base_cap->num_supported &&
                     base_cap->supported_values[j] &&
                     strcmp(base_cap->supported_values[j], choice_raw) == 0 &&
                     cpdbTrUsable(base_cap->human_readable_choices[j], choice_raw))
            {
                g_free(cap->human_readable_choices[j]);
                cap->human_readable_choices[j] =
                    g_strdup(base_cap->human_readable_choices[j]);
                cap->choice_qualities[j] = CPDB_TR_LANG;
            }
            else if (en_cap && j < en_cap->num_supported &&
                     en_cap->supported_values[j] &&
                     strcmp(en_cap->supported_values[j], choice_raw) == 0 &&
                     cpdbTrUsable(en_cap->human_readable_choices[j], choice_raw))
            {
                g_free(cap->human_readable_choices[j]);
                cap->human_readable_choices[j] =
                    g_strdup(en_cap->human_readable_choices[j]);
                cap->choice_qualities[j] = CPDB_TR_FALLBACK_EN;
            }
            else
                cap->choice_qualities[j] = CPDB_TR_NONE;
        }
    }
}

typedef struct
{
    cpdb_printer_obj_t *p;
    cpdb_async_capabilities_callback caller_cb;
    void *user_data;

    char *lang;
    char *base_lang;
    cpdb_capabilities_t *caps;
    cpdb_capabilities_t *base_caps;
    cpdb_capabilities_t *en_caps;
    int stage; /* 0: exact locale, 1: base language, 2: English, 3: merge */
} cpdb_async_caps_obj_t;

static void async_caps_next(cpdb_async_caps_obj_t *a);

static void async_caps_finish(cpdb_async_caps_obj_t *a, int status,
                              cpdb_capabilities_t *caps)
{
    if (a->caller_cb)
        a->caller_cb(a->p, status, caps, a->user_data);
    else if (caps)
        cpdbDeleteCapabilities(caps);

    g_free(a->lang);
    g_free(a->base_lang);
    if (a->base_caps)
        cpdbDeleteCapabilities(a->base_caps);
    if (a->en_caps)
        cpdbDeleteCapabilities(a->en_caps);
    g_free(a);
}

/* The backend does not support GetAllCapabilities: fetch the options
 * asynchronously instead and convert them, like the synchronous version. */
static void async_caps_options_cb(cpdb_printer_obj_t *p, int status,
                                  void *user_data)
{
    cpdb_async_caps_obj_t *a = user_data;

    if (!status || p->options == NULL)
    {
        async_caps_finish(a, FALSE, NULL);
        return;
    }
    async_caps_finish(a, TRUE, options_to_capabilities(p->options));
}

static void async_caps_fetch_cb(PrintBackend *proxy, GAsyncResult *res,
                                gpointer user_data)
{
    cpdb_async_caps_obj_t *a = user_data;
    GError *error = NULL;
    int num_capabilities = 0, num_media = 0;
    GVariant *var = NULL, *media_var = NULL;
    cpdb_capabilities_t *caps = NULL;

    if (!print_backend_call_get_all_capabilities_finish(proxy,
                                                        &num_capabilities,
                                                        &var,
                                                        &num_media,
                                                        &media_var,
                                                        res,
                                                        &error))
    {
        if (a->stage == 0
            && g_error_matches(error, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_METHOD))
        {
            loginfo("cpdbGetAllCapabilitiesAsync: backend %s does not support "
                    "GetAllCapabilities (%s) - falling back to GetAllOptions\n",
                    a->p->backend_name, error->message);
            g_clear_error(&error);
            cpdbAcquireDetails(a->p, async_caps_options_cb, a);
            return;
        }

        logerror("Error getting printer capabilities for %s %s : %s\n",
                 a->p->id, a->p->backend_name,
                 error ? error->message : "unknown error");
        g_clear_error(&error);

        if (a->stage == 0)
        {
            async_caps_finish(a, FALSE, NULL);
            return;
        }
    }
    else
    {
        caps = cpdbGetNewCapabilities();
        unpack_capabilities(num_capabilities, var, num_media, media_var, caps);
        g_variant_unref(var);
        g_variant_unref(media_var);
    }

    if (a->stage == 0)
        a->caps = caps;
    else if (a->stage == 1)
        a->base_caps = caps;
    else
        a->en_caps = caps;

    a->stage++;
    async_caps_next(a);
}

static void async_caps_next(cpdb_async_caps_obj_t *a)
{
    switch (a->stage)
    {
    case 0:
        print_backend_call_get_all_capabilities(a->p->backend_proxy,
                                                a->p->id,
                                                a->lang,
                                                NULL,
                                                (GAsyncReadyCallback) async_caps_fetch_cb,
                                                a);
        return;
    case 1:
        /* Mirror the synchronous ladder: skip when the locale is English
         * or has no region to fall back to. */
        if (strcmp(a->lang, CPDB_FALLBACK_LOCALE) == 0 || a->base_lang == NULL)
        {
            a->stage++;
            async_caps_next(a);
            return;
        }
        print_backend_call_get_all_capabilities(a->p->backend_proxy,
                                                a->p->id,
                                                a->base_lang,
                                                NULL,
                                                (GAsyncReadyCallback) async_caps_fetch_cb,
                                                a);
        return;
    case 2:
        if (strcmp(a->lang, CPDB_FALLBACK_LOCALE) == 0
            || (a->base_lang != NULL
                && strcmp(a->base_lang, CPDB_FALLBACK_LOCALE) == 0))
        {
            a->stage++;
            async_caps_next(a);
            return;
        }
        print_backend_call_get_all_capabilities(a->p->backend_proxy,
                                                a->p->id,
                                                CPDB_FALLBACK_LOCALE,
                                                NULL,
                                                (GAsyncReadyCallback) async_caps_fetch_cb,
                                                a);
        return;
    default:
        break;
    }

    cpdbMergeTranslationTiers(a->caps, a->base_caps, a->en_caps);

    /* Media sizes have no quality field; keep English as fallback */
    if (a->en_caps)
    {
        GHashTableIter media_iter;
        gpointer media_key, media_ptr;

        g_hash_table_iter_init(&media_iter, a->caps->media);
        while (g_hash_table_iter_next(&media_iter, &media_key, &media_ptr))
        {
            cpdb_capability_media_t *m = (cpdb_capability_media_t *) media_ptr;
            cpdb_capability_media_t *en_m = g_hash_table_lookup(a->en_caps->media, m->name);

            if (!en_m)
                continue;
            if (m->human_readable_name
                && strcmp(m->human_readable_name, m->name) == 0
                && en_m->human_readable_name
                && strcmp(en_m->human_readable_name, m->name) != 0)
            {
                g_free(m->human_readable_name);
                m->human_readable_name = g_strdup(en_m->human_readable_name);
            }
        }
    }

    cpdb_capabilities_t *caps = a->caps;
    a->caps = NULL;
    async_caps_finish(a, TRUE, caps);
}

void cpdbGetAllCapabilitiesAsync(cpdb_printer_obj_t *p,
                                 const char *locale,
                                 cpdb_async_capabilities_callback caller_cb,
                                 void *user_data)
{
    cpdb_async_caps_obj_t *a;

    if (p == NULL || p->backend_proxy == NULL)
    {
        logwarn("Invalid params: cpdbGetAllCapabilitiesAsync()\n");
        if (caller_cb)
            caller_cb(p, FALSE, NULL, user_data);
        return;
    }

    a = g_new0(cpdb_async_caps_obj_t, 1);
    a->p = p;
    a->caller_cb = caller_cb;
    a->user_data = user_data;
    a->lang = g_strdup(locale ? locale : "");
    a->base_lang = lang_base(a->lang);
    async_caps_next(a);
}

cpdb_option_t *cpdbGetOption(cpdb_printer_obj_t *p,
                             const char *name)
{    if (p == NULL || name == NULL) 
    {
        logwarn("Invalid params: cpdbGetOption()\n");
        return NULL;
    }
    cpdb_options_t *opts = cpdbGetAllOptions(p);
    if (opts == NULL)
        return NULL;
    return (cpdb_option_t *)(g_hash_table_lookup(opts->table, name));
}

char *cpdbGetDefault(cpdb_printer_obj_t *p,
                     const char *name)
{
    if (p == NULL || name == NULL)
    {
        logwarn("Invalid params: cpdbGetDefault()\n");
        return NULL;
    }

    cpdb_option_t *o = cpdbGetOption(p, name);
    if (!o)
        return NULL;
    return o->default_value;
}

char *cpdbGetSetting(cpdb_printer_obj_t *p,
                     const char *name)
{
    if (p == NULL || name == NULL)
    {
        logwarn("Invalid params: cpdbGetSetting()\n");
        return NULL;
    }

    if (!g_hash_table_contains(p->settings->table, name))
        return NULL;
    return g_hash_table_lookup(p->settings->table, name);
}

char *cpdbGetCurrent(cpdb_printer_obj_t *p,
                     const char *name)
{
    char *set = cpdbGetSetting(p, name);
    if (set)
        return set;

    return cpdbGetDefault(p, name);
}

static void debug_print_settings(cpdb_settings_t *s)
{
    gpointer key, value;
    GHashTableIter iter;

    g_hash_table_iter_init(&iter, s->table);
    while (g_hash_table_iter_next(&iter, &key, &value))
    {
        logdebug("%s -> %s\n", (char *) key, (char *) value);
    }
}

char *cpdbPrintFile(cpdb_printer_obj_t *p,
                    const char *file_path)
{
    char *title, *jobid;

    title = g_path_get_basename(file_path);
    jobid = cpdbPrintFileWithJobTitle(p, file_path, title);
    g_free(title);
    return jobid;
}

char *cpdbPrintFileWithJobTitle(cpdb_printer_obj_t *p,
                    const char *file_path, const char *title)
{
    FILE *file = fopen(file_path, "r");
    if (file == NULL) {
        logerror("Error opening file %s on %s %s: %s\n",
                 file_path, p->id, p->backend_name, strerror(errno));
        return NULL;
    }

    char *jobid = NULL;
    char *socket_path = NULL;
    int fd = cpdbPrintFD(p, &jobid, title, &socket_path);
    if (fd == -1) {
        logerror("Error connecting to backend for printing file %s on %s %s: %s\n",
                 file_path, p->id, p->backend_name, strerror(errno));
        g_free(socket_path);
        fclose(file);
        return NULL;
    }

    char buffer[1024];
    size_t bytesRead;

    while ((bytesRead = fread(buffer, 1, sizeof(buffer), file)) > 0) {
        size_t written = 0;

        /* write() can write fewer bytes than requested and can be
         * interrupted, so keep going until the whole chunk is sent. */
        while (written < bytesRead) {
            ssize_t n = write(fd, buffer + written, bytesRead - written);

            if (n < 0) {
                if (errno == EINTR)
                    continue;

                fclose(file);
                close(fd);
                /*
                * socket_path is NULL when cpdbPrintFD used the FD path (printFd).
                * Only unlink and free when it was populated by the socket fallback.
                */
                if(socket_path != NULL) {
                    unlink(socket_path);
                    g_free(socket_path);
                }
                g_free(jobid);
                logerror("Error sending file %s on %s %s: %s\n",
                         file_path, p->id, p->backend_name, strerror(errno));
                return NULL;
            }
            written += (size_t) n;
        }
    }

    if (ferror(file)) {
        fclose(file);
        close(fd);
        if (socket_path != NULL) {
            unlink(socket_path);
            g_free(socket_path);
        }
        g_free(jobid);
        logerror("Error reading file %s on %s %s\n",
                 file_path, p->id, p->backend_name);
        return NULL;
    }

    fclose(file);
    close(fd);
    /*
    * socket_path is NULL when cpdbPrintFD used the FD path (printFd).
    * Only unlink and free when it was populated by the socket fallback.
    */
    if (socket_path != NULL) {
        unlink(socket_path);
        g_free(socket_path);
    }
    return jobid;
}

int cpdbPrintFD(cpdb_printer_obj_t *p,
                char **jobid, const char *title, char **socket_path)
{
    *jobid       = NULL;
    *socket_path = NULL;

    /*
     * Always attempt the FD-passing path first (printFd D-Bus method).
     *
     * We call the method directly via
     * g_dbus_proxy_call_with_unix_fd_list_sync() rather than the
     * gdbus-codegen-generated print_backend_call_print_fd_sync() wrapper
     * because the generated wrapper does not expose the GUnixFDList output
     * parameter needed to receive a type-'h' return value.
     */
    GError      *error   = NULL;
    GUnixFDList *fd_list = NULL;
    GVariant    *out_params;

    debug_print_settings(p->settings);

    out_params = g_dbus_proxy_call_with_unix_fd_list_sync(
                     G_DBUS_PROXY(p->backend_proxy),
                     "printFd",
                     g_variant_new("(si@a(ss)s)",
                                   p->id,
                                   p->settings->count,
                                   cpdbSerializeToGVariant(p->settings),
                                   title),
                     G_DBUS_CALL_FLAGS_NONE,
                     -1,
                     NULL,      /* no fds to send to backend */
                     &fd_list,  /* receive fd list from backend */
                     NULL,
                     &error);

    if (error != NULL)
    {
        if (g_error_matches(error, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_METHOD))
        {
            /*
             * Backend does not implement printFd — it predates this
             * feature and only has printSocket. Fall back to the legacy
             * socket-file path.
             */
            loginfo("cpdbPrintFD: backend %s does not support printFd "
                    "(%s) — falling back to printSocket\n",
                    p->backend_name, error->message);
            g_error_free(error);
            if (fd_list) g_object_unref(fd_list);
            goto use_socket_path;
        }

        /*
         * Any other error case
         */
        logerror("cpdbPrintFD: printFd failed on %s %s: %s\n",
                 p->id, p->backend_name, error->message);
        g_error_free(error);
        if (fd_list) g_object_unref(fd_list);
        return -1;
    }

    /* printFd succeeded , unpack jobid and fd index from the reply */
    gint fd_index;
    g_variant_get(out_params, "(sh)", jobid, &fd_index);
    g_variant_unref(out_params);

    if (*jobid == NULL || **jobid == '\0')
    {
        logerror("cpdbPrintFD: printFd returned empty job ID "
                 "on %s %s\n", p->id, p->backend_name);
        if (fd_list) g_object_unref(fd_list);
        return -1;
    }

    if (fd_list == NULL)
    {
        logerror("cpdbPrintFD: printFd returned no fd list "
                 "on %s %s\n", p->id, p->backend_name);
        g_free(*jobid);
        *jobid = NULL;
        return -1;
    }

    /*
     * g_unix_fd_list_get() dups the fd out of the list.
     * The caller owns the returned fd and must close it after writing
     * all print data.
     */
    GError *fd_error = NULL;
    int fd = g_unix_fd_list_get(fd_list, fd_index, &fd_error);
    g_object_unref(fd_list);

    if (fd == -1)
    {
        logerror("cpdbPrintFD: failed to extract fd on %s %s: %s\n",
                 p->id, p->backend_name,
                 fd_error ? fd_error->message : "unknown error");
        if (fd_error) g_error_free(fd_error);
        g_free(*jobid);
        *jobid = NULL;
        return -1;
    }

    loginfo("cpdbPrintFD: FD path — job %s on %s %s fd=%d\n",
            *jobid, p->id, p->backend_name, fd);

    /*
     * socket_path stays NULL , callers must guard unlink() on this.
     */
    cpdbSaveSettingsToDisk(p->settings);
    return fd;

    use_socket_path:
    /*
     * Legacy socket-file fallback.
     * Reached only when the backend returned G_DBUS_ERROR_UNKNOWN_METHOD
     * for printFd. 
     */
    *socket_path = cpdbPrintSocket(p, jobid, title);
    if (*socket_path == NULL) {
        logerror("Error getting socket for job on %s %s: %s\n",
                 p->id, p->backend_name, strerror(errno));
        return -1;
    }

    int sfd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (sfd == -1) {
        logerror("cpdbPrintFD: socket() failed: %s\n", strerror(errno));
        return -1;
    }

    struct sockaddr_un server_addr;
    memset(&server_addr, 0, sizeof(server_addr));
    server_addr.sun_family = AF_UNIX;
    strncpy(server_addr.sun_path, *socket_path, sizeof(server_addr.sun_path) - 1);

    int res = connect(sfd, (struct sockaddr *)&server_addr,sizeof(server_addr));
    if (res == -1) {
        logerror("cpdbPrintFD: connect() failed on %s %s path=%s: %s\n",
                 p->id, p->backend_name, *socket_path, strerror(errno));
        close(sfd);
        return -1;
    }

    return sfd;
}

char *cpdbPrintSocket(cpdb_printer_obj_t *p, char **jobid, const char *title)
{
    char *socket;
    GError *error = NULL;   
    debug_print_settings(p->settings);
    print_backend_call_print_socket_sync(p->backend_proxy,
                                       p->id,
                                       p->settings->count,
                                       cpdbSerializeToGVariant(p->settings),
                                       title,
                                       jobid,
                                       &socket,
                                       NULL,
                                       &error);
                                       
    if (error) {
        logerror("Error opening socket on %s %s : %s\n", 
                    p->id, p->backend_name, error->message);
        g_error_free(error);
        return NULL;
    }
    
    if (*jobid == NULL || **jobid == '\0') {
        logerror("Error while trying to create a job on %s %s: Couldn't create a job\n", 
                    p->id, p->backend_name);
        return NULL;
    }

    if (socket == NULL || *socket == '\0') {
        logerror("Error opening socket on %s %s: Couldn't create a socket\n", 
                    p->id, p->backend_name);
        return NULL;
    }
    
    loginfo("Socket opened for printing job %s on %s %s successfully: %s\n",
            *jobid, p->id, p->backend_name, socket);
    cpdbSaveSettingsToDisk(p->settings);
    return socket;
}

typedef struct
{
    cpdb_printer_obj_t *p;
    cpdb_async_print_callback caller_cb;
    void *user_data;
    char *title;
    gboolean connect_socket;
} cpdb_async_print_obj_t;

static int async_print_connect_socket(const char *socket_path)
{
    int sfd;
    struct sockaddr_un server_addr;

    sfd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (sfd == -1)
    {
        logerror("cpdbPrintFDAsync: socket() failed: %s\n", strerror(errno));
        return -1;
    }

    memset(&server_addr, 0, sizeof(server_addr));
    server_addr.sun_family = AF_UNIX;
    strncpy(server_addr.sun_path, socket_path, sizeof(server_addr.sun_path) - 1);

    if (connect(sfd, (struct sockaddr *) &server_addr, sizeof(server_addr)) == -1)
    {
        logerror("cpdbPrintFDAsync: connect() failed on path=%s: %s\n",
                 socket_path, strerror(errno));
        close(sfd);
        return -1;
    }

    return sfd;
}

static void async_print_finish(cpdb_async_print_obj_t *a,
                               int fd, const char *jobid, const char *socket)
{
    if (a->caller_cb)
        a->caller_cb(a->p, fd, jobid, socket, a->user_data);
    g_free(a->title);
    g_free(a);
}

static void async_print_socket_cb(PrintBackend *proxy,
                                  GAsyncResult *res,
                                  gpointer user_data)
{
    cpdb_async_print_obj_t *a = user_data;
    GError *error = NULL;
    char *jobid = NULL, *socket = NULL;
    int fd = -1;
    gboolean ok;

    ok = print_backend_call_print_socket_finish(proxy, &jobid, &socket, res, &error);
    if (!ok)
    {
        logerror("Error opening socket on %s %s : %s\n",
                 a->p->id, a->p->backend_name,
                 error ? error->message : "unknown error");
        g_clear_error(&error);
    }
    else if (jobid == NULL || *jobid == '\0')
    {
        logerror("Error while trying to create a job on %s %s: Couldn't create a job\n",
                 a->p->id, a->p->backend_name);
        ok = FALSE;
    }
    else if (socket == NULL || *socket == '\0')
    {
        logerror("Error opening socket on %s %s: Couldn't create a socket\n",
                 a->p->id, a->p->backend_name);
        ok = FALSE;
    }

    if (!ok)
    {
        g_free(jobid);
        g_free(socket);
        jobid = NULL;
        socket = NULL;
    }
    else
    {
        loginfo("Socket opened for printing job %s on %s %s successfully: %s\n",
                jobid, a->p->id, a->p->backend_name, socket);
        cpdbSaveSettingsToDisk(a->p->settings);
        if (a->connect_socket)
        {
            fd = async_print_connect_socket(socket);
            if (fd == -1)
                logwarn("Could not connect to printing socket %s\n", socket);
        }
    }

    /* Always report completion: a caller waiting on the callback must never
     * hang because the backend returned an error. */
    async_print_finish(a, fd, jobid, socket);
    g_free(jobid);
    g_free(socket);
}

void cpdbPrintSocketAsync(cpdb_printer_obj_t *p,
                          const char *title,
                          cpdb_async_print_callback caller_cb,
                          void *user_data)
{
    cpdb_async_print_obj_t *a;

    if (p == NULL || p->backend_proxy == NULL || title == NULL)
    {
        logwarn("Invalid parameters: cpdbPrintSocketAsync()\n");
        if (caller_cb)
            caller_cb(p, -1, NULL, NULL, user_data);
        return;
    }

    a = g_new0(cpdb_async_print_obj_t, 1);
    a->p = p;
    a->caller_cb = caller_cb;
    a->user_data = user_data;
    a->title = g_strdup(title);

    debug_print_settings(p->settings);
    print_backend_call_print_socket(p->backend_proxy,
                                    p->id,
                                    p->settings->count,
                                    cpdbSerializeToGVariant(p->settings),
                                    title,
                                    NULL,
                                    (GAsyncReadyCallback) async_print_socket_cb,
                                    a);
}

static void async_print_fd_cb(GObject *source,
                              GAsyncResult *res,
                              gpointer user_data)
{
    cpdb_async_print_obj_t *a = user_data;
    GUnixFDList *fd_list = NULL;
    GVariant *out_params;
    GError *error = NULL;
    char *jobid = NULL;
    gint fd_index = 0;
    int fd = -1;

    out_params = g_dbus_proxy_call_with_unix_fd_list_finish(G_DBUS_PROXY(source),
                                                           &fd_list,
                                                           res,
                                                           &error);
    if (out_params == NULL)
    {
        if (g_error_matches(error, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_METHOD))
        {
            loginfo("cpdbPrintFDAsync: backend %s does not support printFd "
                    "(%s) - falling back to printSocket\n",
                    a->p->backend_name, error->message);
            g_clear_error(&error);
            if (fd_list)
                g_object_unref(fd_list);
            a->connect_socket = TRUE;
            print_backend_call_print_socket(a->p->backend_proxy,
                                            a->p->id,
                                            a->p->settings->count,
                                            cpdbSerializeToGVariant(a->p->settings),
                                            a->title,
                                            NULL,
                                            (GAsyncReadyCallback) async_print_socket_cb,
                                            a);
            return;
        }

        logerror("cpdbPrintFDAsync: printFd failed on %s %s: %s\n",
                 a->p->id, a->p->backend_name,
                 error ? error->message : "unknown error");
        g_clear_error(&error);
        if (fd_list)
            g_object_unref(fd_list);
        async_print_finish(a, -1, NULL, NULL);
        return;
    }

    g_variant_get(out_params, "(sh)", &jobid, &fd_index);
    g_variant_unref(out_params);

    if (jobid == NULL || *jobid == '\0' || fd_list == NULL)
    {
        logerror("cpdbPrintFDAsync: printFd returned an empty job ID or no fd list "
                 "on %s %s\n", a->p->id, a->p->backend_name);
        g_free(jobid);
        if (fd_list)
            g_object_unref(fd_list);
        async_print_finish(a, -1, NULL, NULL);
        return;
    }

    GError *fd_error = NULL;
    fd = g_unix_fd_list_get(fd_list, fd_index, &fd_error);
    g_object_unref(fd_list);

    if (fd == -1)
    {
        logerror("cpdbPrintFDAsync: failed to extract fd on %s %s: %s\n",
                 a->p->id, a->p->backend_name,
                 fd_error ? fd_error->message : "unknown error");
        if (fd_error)
            g_error_free(fd_error);
        g_free(jobid);
        async_print_finish(a, -1, NULL, NULL);
        return;
    }

    loginfo("cpdbPrintFDAsync: FD path - job %s on %s %s fd=%d\n",
            jobid, a->p->id, a->p->backend_name, fd);
    cpdbSaveSettingsToDisk(a->p->settings);
    async_print_finish(a, fd, jobid, NULL);
    g_free(jobid);
}

void cpdbPrintFDAsync(cpdb_printer_obj_t *p,
                      const char *title,
                      cpdb_async_print_callback caller_cb,
                      void *user_data)
{
    cpdb_async_print_obj_t *a;

    if (p == NULL || p->backend_proxy == NULL || title == NULL)
    {
        logwarn("Invalid parameters: cpdbPrintFDAsync()\n");
        if (caller_cb)
            caller_cb(p, -1, NULL, NULL, user_data);
        return;
    }

    a = g_new0(cpdb_async_print_obj_t, 1);
    a->p = p;
    a->caller_cb = caller_cb;
    a->user_data = user_data;
    a->title = g_strdup(title);

    debug_print_settings(p->settings);
    g_dbus_proxy_call_with_unix_fd_list(G_DBUS_PROXY(p->backend_proxy),
                                       "printFd",
                                       g_variant_new("(si@a(ss)s)",
                                                     p->id,
                                                     p->settings->count,
                                                     cpdbSerializeToGVariant(p->settings),
                                                     title),
                                       G_DBUS_CALL_FLAGS_NONE,
                                       -1,
                                       NULL,
                                       NULL,
                                       async_print_fd_cb,
                                       a);
}

typedef struct
{
    cpdb_printer_obj_t *p;
    cpdb_async_string_callback caller_cb;
    void *user_data;
    GInputStream *in;
    GOutputStream *out;
    char *jobid;
    char *socket_path;
    char buffer[1024];
} cpdb_async_print_file_obj_t;

static void print_file_finish(cpdb_async_print_file_obj_t *fa, gboolean status)
{
    if (fa->in)
        g_object_unref(fa->in);
    if (fa->out)
        g_object_unref(fa->out);
    if (fa->socket_path)
    {
        unlink(fa->socket_path);
        g_free(fa->socket_path);
    }
    if (fa->caller_cb)
        fa->caller_cb(fa->p, status, status ? fa->jobid : NULL, fa->user_data);
    g_free(fa->jobid);
    g_free(fa);
}

static void print_file_write_next(cpdb_async_print_file_obj_t *fa);

static void print_file_write_cb(GObject *source,
                                GAsyncResult *res,
                                gpointer user_data)
{
    cpdb_async_print_file_obj_t *fa = user_data;
    GError *error = NULL;
    gsize written;

    /* write_all guarantees the whole chunk is written (or fails); a plain
     * write on a SOCK_STREAM socket can short-write and silently truncate
     * the job. */
    if (!g_output_stream_write_all_finish(G_OUTPUT_STREAM(source), res,
                                           &written, &error))
    {
        logerror("Error sending print data on %s %s: %s\n",
                 fa->p->id, fa->p->backend_name,
                 error ? error->message : "unknown error");
        g_clear_error(&error);
        print_file_finish(fa, FALSE);
        return;
    }

    (void) written;
    print_file_write_next(fa);
}

static void print_file_write_next(cpdb_async_print_file_obj_t *fa)
{
    GError *error = NULL;
    gssize n;

    n = g_input_stream_read(fa->in, fa->buffer, sizeof(fa->buffer), NULL, &error);
    if (n < 0)
    {
        logerror("Error reading print data for %s %s: %s\n",
                 fa->p->id, fa->p->backend_name,
                 error ? error->message : "unknown error");
        g_clear_error(&error);
        print_file_finish(fa, FALSE);
        return;
    }
    if (n == 0)
    {
        print_file_finish(fa, TRUE);
        return;
    }

    g_output_stream_write_all_async(fa->out, fa->buffer, n, G_PRIORITY_DEFAULT,
                                    NULL, print_file_write_cb, fa);
}

static void print_file_fd_cb(cpdb_printer_obj_t *p,
                             int fd,
                             const char *jobid,
                             const char *socket_path,
                             void *user_data)
{
    cpdb_async_print_file_obj_t *fa = user_data;

    if (fd < 0)
    {
        if (socket_path)
            unlink(socket_path);
        print_file_finish(fa, FALSE);
        return;
    }

    fa->jobid = g_strdup(jobid);
    fa->socket_path = g_strdup(socket_path);
    fa->out = g_unix_output_stream_new(fd, TRUE);

    print_file_write_next(fa);
}

static void print_file_async(cpdb_printer_obj_t *p,
                             const char *file_path,
                             const char *title,
                             cpdb_async_string_callback caller_cb,
                             void *user_data)
{
    GFile *file;
    GError *error = NULL;
    GInputStream *in;
    cpdb_async_print_file_obj_t *fa;

    file = g_file_new_for_path(file_path);
    in = (GInputStream *) g_file_read(file, NULL, &error);
    g_object_unref(file);

    if (in == NULL)
    {
        logerror("Error opening file %s on %s %s: %s\n",
                 file_path, p->id, p->backend_name,
                 error ? error->message : "unknown error");
        g_clear_error(&error);
        if (caller_cb)
            caller_cb(p, FALSE, NULL, user_data);
        return;
    }

    fa = g_new0(cpdb_async_print_file_obj_t, 1);
    fa->p = p;
    fa->caller_cb = caller_cb;
    fa->user_data = user_data;
    fa->in = in;

    cpdbPrintFDAsync(p, title, print_file_fd_cb, fa);
}

void cpdbPrintFileAsync(cpdb_printer_obj_t *p,
                        const char *file_path,
                        cpdb_async_string_callback caller_cb,
                        void *user_data)
{
    char *title;

    if (p == NULL || file_path == NULL)
    {
        logwarn("Invalid parameters: cpdbPrintFileAsync()\n");
        if (caller_cb)
            caller_cb(p, FALSE, NULL, user_data);
        return;
    }

    title = g_path_get_basename(file_path);
    print_file_async(p, file_path, title, caller_cb, user_data);
    g_free(title);
}

void cpdbPrintFileWithJobTitleAsync(cpdb_printer_obj_t *p,
                                    const char *file_path,
                                    const char *title,
                                    cpdb_async_string_callback caller_cb,
                                    void *user_data)
{
    if (p == NULL || file_path == NULL || title == NULL)
    {
        logwarn("Invalid parameters: cpdbPrintFileWithJobTitleAsync()\n");
        if (caller_cb)
            caller_cb(p, FALSE, NULL, user_data);
        return;
    }

    print_file_async(p, file_path, title, caller_cb, user_data);
}

void cpdbAddSettingToPrinter(cpdb_printer_obj_t *p,
                             const char *name,
                             const char *val)
{
    if (p == NULL || name == NULL)
    {
        logwarn("Invalid params: cpdbAddSettingToPrinter()\n");
        return;
    }

    cpdbAddSetting(p->settings, name, val);
}

gboolean cpdbClearSettingFromPrinter(cpdb_printer_obj_t *p,
                                     const char *name)
{
    if (p == NULL || name == NULL)
    {
        logwarn("Invalid params: cpdbClearSettingFromPrinter()\n");
        return FALSE;
    }
    return cpdbClearSetting(p->settings, name);
}

void cpdbPicklePrinterToFile(cpdb_printer_obj_t *p,
                             const char *filename,
                             const cpdb_frontend_obj_t *parent_dialog)
{
	FILE *fp;
	char *path;
    int fd;
    const char *unique_bus_name;
    GHashTableIter iter;
    gpointer key, value;
    GError *error = NULL;
	
    print_backend_call_keep_alive_sync(p->backend_proxy, NULL, &error);
    if (error)
    {
        logerror("Error keeping backend %s alive : %s\n",
                    p->backend_name, error->message);
        g_error_free(error);
        return;
    }
    loginfo("Keeping backend %s alive\n", p->backend_name);
    
    path = cpdbGetAbsolutePath(filename);
    if ((fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0600)) < 0 ||
        (fp = fdopen(fd, "w")) == NULL)
    {
        logerror("Error pickling printer %s %s : Couldn't open %s for writing\n",
                    p->id, p->backend_name, path);
        if (fd >= 0)
            close(fd);
        return;
    }

    unique_bus_name = g_dbus_connection_get_unique_name(parent_dialog->connection);
    if (unique_bus_name == NULL)
    {
        logerror("Error pickling printer %s %s: Couldn't get unique bus name\n",
                    p->id, p->backend_name);
        fclose(fp);
        return;
    }
    
    fprintf(fp, "%s#\n", unique_bus_name);
    fprintf(fp, "%s#\n", p->backend_name);
    fprintf(fp, "%s#\n", p->id);
    fprintf(fp, "%s#\n", p->name);
    fprintf(fp, "%s#\n", p->location);
    fprintf(fp, "%s#\n", p->info);
    fprintf(fp, "%s#\n", p->make_and_model);
    fprintf(fp, "%s#\n", p->state);
    fprintf(fp, "%d\n", p->accepting_jobs);

    /* Not pickling the cpdb_options_t, 
     * because it can be reconstructed by querying the backend */

    fprintf(fp, "%d\n", p->settings->count);
    g_hash_table_iter_init(&iter, p->settings->table);
    while (g_hash_table_iter_next(&iter, &key, &value))
    {
        fprintf(fp, "%s#%s#\n", (char *)key, (char *)value);
    }
    loginfo("Pickled printer %s %s to %s\n",
            p->id, p->backend_name, path);
    
    fclose(fp);
    free(path);
}

cpdb_printer_obj_t *cpdbResurrectPrinterFromFile(const char *filename)
{
    FILE *fp;
    int count;
    char buf[CPDB_BSIZE];
    GDBusConnection *connection;
    char *name, *value, *path = NULL;
    char *service_name = NULL, *previous_parent_dialog = NULL;
    GError *error = NULL;
    cpdb_printer_obj_t *p;
    gboolean accepting_jobs;
    int num_printers;
    GVariant *printers;

    path = cpdbGetAbsolutePath(filename);
    if ((fp = fopen(path, "r")) == NULL)
    {
        logerror("Error resurrecting printer : Couldn't open %s for reading\n",
		 path);
        goto failed;
    }

    p = cpdbGetNewPrinterObj();

    if (fgets(buf, sizeof(buf), fp) == NULL)
        goto parse_error;
    previous_parent_dialog = g_strdup(strtok(buf, "#"));

    if (fgets(buf, sizeof(buf), fp) == NULL)
        goto parse_error;
    p->backend_name = g_strdup(strtok(buf, "#"));
    
    service_name = g_strconcat(CPDB_BACKEND_PREFIX, p->backend_name, NULL);
    if ((connection = cpdbGetDbusConnection()) == NULL)
    {
        logerror("Error resurrecting printer : Couldn't get dbus connection\n");
        goto failed;
    }
    p->backend_proxy = cpdbCreateBackend(connection,
                                         service_name);
    free(service_name);
    service_name = NULL;
    print_backend_call_replace_sync(p->backend_proxy, 
                                    previous_parent_dialog, 
                                    NULL, 
                                    &error);
    if (error)
    {
        logerror("Error replacing resurrected printer : %s\n",
                    error->message); 
        g_error_free(error);
        goto failed;
    }

    if (fgets(buf, sizeof(buf), fp) == NULL)
        goto parse_error;
    p->id = g_strdup(strtok(buf, "#"));

    if (fgets(buf, sizeof(buf), fp) == NULL)
        goto parse_error;
    p->name = g_strdup(strtok(buf, "#"));

    if (fgets(buf, sizeof(buf), fp) == NULL)
        goto parse_error;
    p->location = g_strdup(strtok(buf, "#"));

    if (fgets(buf, sizeof(buf), fp) == NULL)
        goto parse_error;
    p->info = g_strdup(strtok(buf, "#"));

    if (fgets(buf, sizeof(buf), fp) == NULL)
        goto parse_error;
    p->make_and_model = g_strdup(strtok(buf, "#"));

    if (fgets(buf, sizeof(buf), fp) == NULL)
        goto parse_error;
    p->state = g_strdup(strtok(buf, "#"));

    if (fscanf(fp, "%d\n", &p->accepting_jobs) == 0)
        goto parse_error;
    
    cpdbDebugPrinter(p);

    if (fscanf(fp, "%d\n", &count) == 0)
        goto parse_error;
    while (count--)
    {
        if (fgets(buf, sizeof(buf), fp) == NULL)
            goto parse_error;
        name = strtok(buf, "#");
        value = strtok(NULL, "#");
        cpdbAddSetting(p->settings, name, value);
    }

    /*
     * The backend only knows the printers of frontends which asked it for
     * its printer list. The dialog which pickled this printer can be gone,
     * for example because an earlier resurrection already took it over or
     * because the backend got restarted. Then register ourselves with the
     * backend by fetching its printer list again.
     */
    print_backend_call_is_accepting_jobs_sync(p->backend_proxy, p->id,
                                              &accepting_jobs, NULL, &error);
    if (error)
    {
        logdebug("Printer %s %s unknown to backend (%s), fetching printer list\n",
                 p->id, p->backend_name, error->message);
        g_clear_error(&error);
        print_backend_call_get_all_printers_sync(p->backend_proxy,
                                                 &num_printers, &printers,
                                                 NULL, &error);
        if (error)
        {
            logerror("Error resurrecting printer : Couldn't get printer list from %s : %s\n",
                     p->backend_name, error->message);
            g_clear_error(&error);
            goto failed;
        }
        g_variant_unref(printers);
    }

    loginfo("Resurrected printer %s %s from %s\n", 
            p->id, p->backend_name, filename);

    fclose(fp);
    free(path);
    free(previous_parent_dialog);
    return p;

parse_error:
    logerror("Error resurrecting printer : Coudln't parse %s\n", path);
    
failed:
    if (fp)
        fclose(fp);
    free(path);
    if (service_name)
        free(service_name);
    if (previous_parent_dialog)
        free(previous_parent_dialog);
    return NULL;
}

static char *lang_base(const char *locale)
{
    if (locale == NULL || *locale == '\0')
        return NULL;

    const char *sep = strchr(locale, '_');
    if (sep == NULL || sep == locale)
        return NULL;

    return g_strndup(locale, sep - locale);
}

static gboolean cpdbTrUsable(const char *translation,
                             const char *raw_name)
{
    return (translation != NULL && translation[0] != '\0'
            && strcmp(translation, raw_name) != 0);
}

static char *tr_fetch_option(cpdb_printer_obj_t *p,
                               const char *option_name,
                               const char *unused,
                               const char *locale)
{
    char *translation = NULL;
    GError *error = NULL;

    (void)unused;

    print_backend_call_get_option_translation_sync(p->backend_proxy,
                                                   p->id,
                                                   option_name,
                                                   locale,
                                                   &translation,
                                                   NULL,
                                                   &error);
    if (error)
    {
        logerror("Error getting translation for option=%s;locale=%s;printer=%s#%s; : %s\n",
                    option_name, locale,
                    p->id, p->backend_name, error->message);
        g_error_free(error);
        return NULL;
    }

    logdebug("Obtained translation=%s; for option=%s;locale=%s;printer=%s#%s;\n",
                translation, option_name, locale, p->id, p->backend_name);
    return translation;
}

static char *tr_fetch_choice(cpdb_printer_obj_t *p,
                               const char *choice_name,
                               const char *option_name,
                               const char *locale)
{
    char *translation = NULL;
    GError *error = NULL;

    print_backend_call_get_choice_translation_sync(p->backend_proxy,
                                                   p->id,
                                                   option_name,
                                                   choice_name,
                                                   locale,
                                                   &translation,
                                                   NULL,
                                                   &error);
    if (error)
    {
        logerror("Error getting translation for option=%s;choice=%s;locale=%s;printer=%s#%s; : %s\n",
                    option_name, choice_name, locale,
                    p->id, p->backend_name, error->message);
        g_error_free(error);
        return NULL;
    }

    logdebug("Obtained translation=%s; for option=%s;choice=%s;locale=%s;printer=%s#%s;\n",
                translation, option_name, choice_name, locale,
                p->id, p->backend_name);
    return translation;
}

static char *tr_fetch_group(cpdb_printer_obj_t *p,
                              const char *group_name,
                              const char *unused,
                              const char *locale)
{
    char *translation = NULL;
    GError *error = NULL;

    (void)unused;

    print_backend_call_get_group_translation_sync(p->backend_proxy,
                                                  p->id,
                                                  group_name,
                                                  locale,
                                                  &translation,
                                                  NULL,
                                                  &error);
    if (error)
    {
        logerror("Error getting translation for group=%s;locale=%s;printer=%s#%s; : %s\n",
                    group_name, locale,
                    p->id, p->backend_name, error->message);
        g_error_free(error);
        return NULL;
    }

    logdebug("Obtained translation=%s; for group=%s;locale=%s;printer=%s#%s;\n",
                translation, group_name, locale, p->id, p->backend_name);
    return translation;
}

/*
 * 'tr_ladder()' - Resolve a translation following the quality ladder:
 * exact locale -> base language -> English -> none.
 *
 * cache_key is consumed (freed) by this function.
 */
static char *tr_ladder(cpdb_printer_obj_t *p,
                          const char *raw_name,
                          const char *locale,
                          char *cache_key,
                          const char *extra,
                          char *(*fetch)(cpdb_printer_obj_t *, const char *,
                                         const char *, const char *),
                          cpdb_translation_quality_t *quality)
{
    char *translation = NULL;
    char *base = NULL;
    cpdb_translation_quality_t qual = CPDB_TR_NONE;
    gboolean need_en;

    if (quality)
        *quality = CPDB_TR_NONE;

    if (p == NULL || raw_name == NULL || locale == NULL)
    {
        logwarn("Invalid parameters: translation function\n");
        g_free(cache_key);
        return NULL;
    }

    /* Translations for this locale already fetched in bulk: use the table */
    if (p->locale != NULL && strcmp(p->locale, locale) == 0)
    {
        translation = g_hash_table_lookup(p->translations, cache_key);
        g_free(cache_key);
        cache_key = NULL;
        if (translation)
        {
            logdebug("Found translation=%s; for locale=%s;printer=%s#%s;\n",
                        translation, locale, p->id, p->backend_name);
            qual = cpdbTrUsable(translation, raw_name) ? CPDB_TR_EXACT
                                                       : CPDB_TR_NONE;
            if (quality)
                *quality = qual;
            return g_strdup(translation);
        }
    }
    g_free(cache_key);

    /* Exact locale */
    translation = fetch(p, raw_name, extra, locale);
    if (cpdbTrUsable(translation, raw_name))
    {
        qual = CPDB_TR_EXACT;
        goto done;
    }
    g_free(translation);
    translation = NULL;

    /* Base language, only when the locale has a region */
    if ((base = lang_base(locale)) != NULL)
    {
        translation = fetch(p, raw_name, extra, base);
        if (cpdbTrUsable(translation, raw_name))
        {
            qual = CPDB_TR_LANG;
            goto done;
        }
        g_free(translation);
        translation = NULL;
    }

    /* English fallback, unless the locale already is en or en_xx */
    need_en = (strcmp(locale, CPDB_FALLBACK_LOCALE) != 0
               && (base == NULL
                   || strcmp(base, CPDB_FALLBACK_LOCALE) != 0));
    if (need_en)
    {
        translation = fetch(p, raw_name, extra, CPDB_FALLBACK_LOCALE);
        if (cpdbTrUsable(translation, raw_name))
        {
            qual = CPDB_TR_FALLBACK_EN;
            goto done;
        }
        g_free(translation);
        translation = NULL;
    }

    /* No usable translation found anywhere: echo the raw name */
    translation = g_strdup(raw_name);
    qual = CPDB_TR_NONE;

done:
    g_free(base);
    if (quality)
        *quality = qual;
    return translation;
}

char *cpdbGetOptionTranslation(cpdb_printer_obj_t *p,
                               const char *option_name,
                               const char *locale)
{
    cpdb_translation_quality_t quality;

    return cpdbGetOptionTranslationWithQuality(p, option_name, locale, &quality);
}

char *cpdbGetOptionTranslationWithQuality(cpdb_printer_obj_t *p,
                                          const char *option_name,
                                          const char *locale,
                                          cpdb_translation_quality_t *quality)
{
    char *cache_key;

    if (p == NULL || option_name == NULL || locale == NULL)
    {
        logwarn("Invalid paramaters: cpdbGetOptionTranslationWithQuality()\n");
        if (quality)
            *quality = CPDB_TR_NONE;
        return NULL;
    }

    cache_key = cpdbConcatSep(CPDB_OPT_PREFIX, option_name);
    return tr_ladder(p, option_name, locale, cache_key, NULL,
                        tr_fetch_option, quality);
}

char *cpdbGetChoiceTranslation(cpdb_printer_obj_t *p,
                               const char *option_name,
                               const char *choice_name,
                               const char *locale)
{
    cpdb_translation_quality_t quality;

    return cpdbGetChoiceTranslationWithQuality(p, option_name, choice_name,
                                               locale, &quality);
}

char *cpdbGetChoiceTranslationWithQuality(cpdb_printer_obj_t *p,
                                          const char *option_name,
                                          const char *choice_name,
                                          const char *locale,
                                          cpdb_translation_quality_t *quality)
{
    char *name_key, *cache_key;

    if (p == NULL || option_name == NULL || choice_name == NULL || locale == NULL)
    {
        logwarn("Invalid paramaters: cpdbGetChoiceTranslationWithQuality()\n");
        if (quality)
            *quality = CPDB_TR_NONE;
        return NULL;
    }

    name_key = cpdbConcatSep(CPDB_OPT_PREFIX, option_name);
    cache_key = cpdbConcatSep(name_key, choice_name);
    free(name_key);
    return tr_ladder(p, choice_name, locale, cache_key, option_name,
                        tr_fetch_choice, quality);
}

char *cpdbGetGroupTranslation(cpdb_printer_obj_t *p,
                              const char *group_name,
                              const char *locale)
{
    cpdb_translation_quality_t quality;

    return cpdbGetGroupTranslationWithQuality(p, group_name, locale, &quality);
}

char *cpdbGetGroupTranslationWithQuality(cpdb_printer_obj_t *p,
                                         const char *group_name,
                                         const char *locale,
                                         cpdb_translation_quality_t *quality)
{
    char *cache_key;

    if (p == NULL || group_name == NULL || locale == NULL)
    {
        logwarn("Invalid paramaters: cpdbGetGroupTranslationWithQuality()\n");
        if (quality)
            *quality = CPDB_TR_NONE;
        return NULL;
    }

    cache_key = cpdbConcatSep(CPDB_GRP_PREFIX, group_name);
    return tr_ladder(p, group_name, locale, cache_key, NULL,
                        tr_fetch_group, quality);
}

typedef gboolean (*cpdb_async_tr_finish_t)(PrintBackend *, gchar **,
                                           GAsyncResult *, GError **);
typedef void (*cpdb_async_tr_call_t)(cpdb_printer_obj_t *, const char *,
                                     const char *, const char *,
                                     GAsyncReadyCallback, gpointer);

typedef struct
{
    cpdb_printer_obj_t *p;
    cpdb_async_string_callback caller_cb;
    cpdb_async_translation_callback quality_cb;
    void *user_data;

    cpdb_async_tr_call_t call;
    cpdb_async_tr_finish_t finish;
    char *raw_name;
    char *extra;          /* option name, for choices */
    char *locale;
    char *base;
    char *current_locale;
    int stage;            /* 0: exact, 1: base language, 2: English, 3: none */
    cpdb_translation_quality_t quality;
} cpdb_async_tr_obj_t;

static void async_tr_next(cpdb_async_tr_obj_t *a);

static void async_tr_call_option(cpdb_printer_obj_t *p, const char *name,
                                 const char *extra, const char *locale,
                                 GAsyncReadyCallback cb, gpointer ud)
{
    (void) extra;
    print_backend_call_get_option_translation(p->backend_proxy, p->id, name,
                                              locale, NULL, cb, ud);
}

static void async_tr_call_choice(cpdb_printer_obj_t *p, const char *name,
                                 const char *extra, const char *locale,
                                 GAsyncReadyCallback cb, gpointer ud)
{
    print_backend_call_get_choice_translation(p->backend_proxy, p->id, extra,
                                              name, locale, NULL, cb, ud);
}

static void async_tr_call_group(cpdb_printer_obj_t *p, const char *name,
                                const char *extra, const char *locale,
                                GAsyncReadyCallback cb, gpointer ud)
{
    (void) extra;
    print_backend_call_get_group_translation(p->backend_proxy, p->id, name,
                                             locale, NULL, cb, ud);
}

static gboolean async_tr_finish_option(PrintBackend *proxy, gchar **out,
                                       GAsyncResult *res, GError **error)
{
    return print_backend_call_get_option_translation_finish(proxy, out, res, error);
}

static gboolean async_tr_finish_choice(PrintBackend *proxy, gchar **out,
                                       GAsyncResult *res, GError **error)
{
    return print_backend_call_get_choice_translation_finish(proxy, out, res, error);
}

static gboolean async_tr_finish_group(PrintBackend *proxy, gchar **out,
                                      GAsyncResult *res, GError **error)
{
    return print_backend_call_get_group_translation_finish(proxy, out, res, error);
}

static void async_tr_finish(cpdb_async_tr_obj_t *a, int status, const char *result)
{
    if (a->quality_cb)
        a->quality_cb(a->p, status, result, a->quality, a->user_data);
    else if (a->caller_cb)
        a->caller_cb(a->p, status, result, a->user_data);

    g_free(a->raw_name);
    g_free(a->extra);
    g_free(a->locale);
    g_free(a->base);
    g_free(a->current_locale);
    g_free(a);
}

static void async_tr_fetch_cb(PrintBackend *proxy,
                              GAsyncResult *res,
                              gpointer user_data)
{
    cpdb_async_tr_obj_t *a = user_data;
    GError *error = NULL;
    char *translation = NULL;
    gboolean ok = FALSE;

    ok = a->finish(proxy, &translation, res, &error);

    if (!ok)
    {
        logerror("Error getting translation for %s;locale=%s;printer=%s#%s; : %s\n",
                 a->raw_name, a->current_locale,
                 a->p->id, a->p->backend_name,
                 error ? error->message : "unknown error");
        g_clear_error(&error);
        g_free(translation);
        translation = NULL;
    }

    if (cpdbTrUsable(translation, a->raw_name))
    {
        if (a->stage == 0)
            a->quality = CPDB_TR_EXACT;
        else if (a->stage == 1)
            a->quality = CPDB_TR_LANG;
        else
            a->quality = CPDB_TR_FALLBACK_EN;
        async_tr_finish(a, TRUE, translation);
        g_free(translation);
        return;
    }

    g_free(translation);
    g_free(a->current_locale);
    a->current_locale = NULL;
    a->stage++;
    async_tr_next(a);
}

static void async_tr_next(cpdb_async_tr_obj_t *a)
{
    switch (a->stage)
    {
    case 0:
        a->current_locale = g_strdup(a->locale);
        break;
    case 1:
        if (a->base == NULL)
        {
            a->stage++;
            async_tr_next(a);
            return;
        }
        a->current_locale = g_strdup(a->base);
        break;
    case 2:
        if (strcmp(a->locale, CPDB_FALLBACK_LOCALE) == 0
            || (a->base != NULL && strcmp(a->base, CPDB_FALLBACK_LOCALE) == 0))
        {
            a->stage++;
            async_tr_next(a);
            return;
        }
        a->current_locale = g_strdup(CPDB_FALLBACK_LOCALE);
        break;
    default:
        /* No usable translation found anywhere: echo the raw name */
        a->quality = CPDB_TR_NONE;
        async_tr_finish(a, TRUE, a->raw_name);
        return;
    }

    a->call(a->p, a->raw_name, a->extra, a->current_locale,
            (GAsyncReadyCallback) async_tr_fetch_cb, a);
}

static gboolean async_tr_cached(cpdb_printer_obj_t *p,
                                const char *raw_name,
                                const char *locale,
                                const char *cache_key,
                                cpdb_async_string_callback caller_cb,
                                cpdb_async_translation_callback quality_cb,
                                void *user_data)
{
    const char *translation;
    cpdb_translation_quality_t quality = CPDB_TR_NONE;

    if (p->locale == NULL || strcmp(p->locale, locale) != 0)
        return FALSE;

    translation = g_hash_table_lookup(p->translations, cache_key);
    if (translation == NULL)
        return FALSE;

    logdebug("Found translation=%s; for locale=%s;printer=%s#%s;\n",
             translation, locale, p->id, p->backend_name);
    if (cpdbTrUsable(translation, raw_name))
        quality = CPDB_TR_EXACT;
    if (quality_cb)
        quality_cb(p, TRUE, translation, quality, user_data);
    else if (caller_cb)
        caller_cb(p, TRUE, translation, user_data);
    return TRUE;
}

static void async_tr_start(cpdb_printer_obj_t *p,
                           cpdb_async_tr_call_t call,
                           cpdb_async_tr_finish_t finish,
                           const char *raw_name,
                           const char *extra,
                           const char *locale,
                           char *cache_key,
                           cpdb_async_string_callback caller_cb,
                           cpdb_async_translation_callback quality_cb,
                           void *user_data)
{
    cpdb_async_tr_obj_t *a;

    if (async_tr_cached(p, raw_name, locale, cache_key,
                        caller_cb, quality_cb, user_data))
    {
        g_free(cache_key);
        return;
    }
    g_free(cache_key);

    a = g_new0(cpdb_async_tr_obj_t, 1);
    a->p = p;
    a->caller_cb = caller_cb;
    a->quality_cb = quality_cb;
    a->user_data = user_data;
    a->call = call;
    a->finish = finish;
    a->raw_name = g_strdup(raw_name);
    a->extra = g_strdup(extra);
    a->locale = g_strdup(locale);
    a->base = lang_base(locale);
    async_tr_next(a);
}

void cpdbGetOptionTranslationAsync(cpdb_printer_obj_t *p,
                                   const char *option_name,
                                   const char *locale,
                                   cpdb_async_string_callback caller_cb,
                                   void *user_data)
{
    char *cache_key;

    if (p == NULL || option_name == NULL || locale == NULL)
    {
        logwarn("Invalid parameters: cpdbGetOptionTranslationAsync()\n");
        if (caller_cb)
            caller_cb(p, FALSE, NULL, user_data);
        return;
    }
    if (p->backend_proxy == NULL)
    {
        logwarn("Invalid parameters: cpdbGetOptionTranslationAsync(): printer has no backend\n");
        if (caller_cb)
            caller_cb(p, FALSE, NULL, user_data);
        return;
    }

    cache_key = cpdbConcatSep(CPDB_OPT_PREFIX, option_name);
    async_tr_start(p, async_tr_call_option, async_tr_finish_option,
                   option_name, NULL, locale, cache_key,
                   caller_cb, NULL, user_data);
}

void cpdbGetChoiceTranslationAsync(cpdb_printer_obj_t *p,
                                   const char *option_name,
                                   const char *choice_name,
                                   const char *locale,
                                   cpdb_async_string_callback caller_cb,
                                   void *user_data)
{
    char *name_key, *cache_key;

    if (p == NULL || option_name == NULL || choice_name == NULL || locale == NULL)
    {
        logwarn("Invalid parameters: cpdbGetChoiceTranslationAsync()\n");
        if (caller_cb)
            caller_cb(p, FALSE, NULL, user_data);
        return;
    }
    if (p->backend_proxy == NULL)
    {
        logwarn("Invalid parameters: cpdbGetChoiceTranslationAsync(): printer has no backend\n");
        if (caller_cb)
            caller_cb(p, FALSE, NULL, user_data);
        return;
    }


    name_key = cpdbConcatSep(CPDB_OPT_PREFIX, option_name);
    cache_key = cpdbConcatSep(name_key, choice_name);
    g_free(name_key);
    async_tr_start(p, async_tr_call_choice, async_tr_finish_choice,
                   choice_name, option_name, locale, cache_key,
                   caller_cb, NULL, user_data);
}

void cpdbGetGroupTranslationAsync(cpdb_printer_obj_t *p,
                                  const char *group_name,
                                  const char *locale,
                                  cpdb_async_string_callback caller_cb,
                                  void *user_data)
{
    char *cache_key;

    if (p == NULL || group_name == NULL || locale == NULL)
    {
        logwarn("Invalid parameters: cpdbGetGroupTranslationAsync()\n");
        if (caller_cb)
            caller_cb(p, FALSE, NULL, user_data);
        return;
    }
    if (p->backend_proxy == NULL)
    {
        logwarn("Invalid parameters: cpdbGetGroupTranslationAsync(): printer has no backend\n");
        if (caller_cb)
            caller_cb(p, FALSE, NULL, user_data);
        return;
    }

    cache_key = cpdbConcatSep(CPDB_GRP_PREFIX, group_name);
    async_tr_start(p, async_tr_call_group, async_tr_finish_group,
                   group_name, NULL, locale, cache_key,
                   caller_cb, NULL, user_data);
}

void cpdbGetOptionTranslationWithQualityAsync(cpdb_printer_obj_t *p,
                                              const char *option_name,
                                              const char *locale,
                                              cpdb_async_translation_callback caller_cb,
                                              void *user_data)
{
    char *cache_key;

    if (p == NULL || option_name == NULL || locale == NULL || p->backend_proxy == NULL)
    {
        logwarn("Invalid parameters: cpdbGetOptionTranslationWithQualityAsync()\n");
        if (caller_cb)
            caller_cb(p, FALSE, NULL, CPDB_TR_NONE, user_data);
        return;
    }

    cache_key = cpdbConcatSep(CPDB_OPT_PREFIX, option_name);
    async_tr_start(p, async_tr_call_option, async_tr_finish_option,
                   option_name, NULL, locale, cache_key,
                   NULL, caller_cb, user_data);
}

void cpdbGetChoiceTranslationWithQualityAsync(cpdb_printer_obj_t *p,
                                              const char *option_name,
                                              const char *choice_name,
                                              const char *locale,
                                              cpdb_async_translation_callback caller_cb,
                                              void *user_data)
{
    char *name_key, *cache_key;

    if (p == NULL || option_name == NULL || choice_name == NULL
        || locale == NULL || p->backend_proxy == NULL)
    {
        logwarn("Invalid parameters: cpdbGetChoiceTranslationWithQualityAsync()\n");
        if (caller_cb)
            caller_cb(p, FALSE, NULL, CPDB_TR_NONE, user_data);
        return;
    }

    name_key = cpdbConcatSep(CPDB_OPT_PREFIX, option_name);
    cache_key = cpdbConcatSep(name_key, choice_name);
    g_free(name_key);
    async_tr_start(p, async_tr_call_choice, async_tr_finish_choice,
                   choice_name, option_name, locale, cache_key,
                   NULL, caller_cb, user_data);
}

void cpdbGetGroupTranslationWithQualityAsync(cpdb_printer_obj_t *p,
                                             const char *group_name,
                                             const char *locale,
                                             cpdb_async_translation_callback caller_cb,
                                             void *user_data)
{
    char *cache_key;

    if (p == NULL || group_name == NULL || locale == NULL || p->backend_proxy == NULL)
    {
        logwarn("Invalid parameters: cpdbGetGroupTranslationWithQualityAsync()\n");
        if (caller_cb)
            caller_cb(p, FALSE, NULL, CPDB_TR_NONE, user_data);
        return;
    }

    cache_key = cpdbConcatSep(CPDB_GRP_PREFIX, group_name);
    async_tr_start(p, async_tr_call_group, async_tr_finish_group,
                   group_name, NULL, locale, cache_key,
                   NULL, caller_cb, user_data);
}

void cpdbGetAllTranslations(cpdb_printer_obj_t *p,
                            const char *locale)
{
    GVariant *translations;
    GError *error = NULL;

    if (p == NULL || locale == NULL)
    {
        logwarn("Invalid parameters: cpdbGetAllTranslations()\n");
        return;
    }

    if (p->locale != NULL && strcmp(p->locale, locale) == 0)
        return;

    print_backend_call_get_all_translations_sync(p->backend_proxy,
                                                 p->id,
                                                 locale,
                                                 &translations,
                                                 NULL,
                                                 &error);
    if (error)
    {
        logerror("Error getting printer translations in %s for %s %s : %s\n",
                    locale, p->id, p->backend_name, error->message);
        g_error_free(error);
        return;
    }
    logdebug("Fetched translations for printer %s %s\n", p->id, p->backend_name);

    cpdbDeleteTranslations(p);
    p->locale = g_strdup(locale);
    p->translations = unpack_translations(translations);

    if (strcmp(locale, CPDB_FALLBACK_LOCALE) != 0)
    {
        GError *en_error = NULL;
        GVariant *en_variant = NULL;
        print_backend_call_get_all_translations_sync(p->backend_proxy,
                                                     p->id,
                                                     CPDB_FALLBACK_LOCALE,
                                                     &en_variant,
                                                     NULL,
                                                     &en_error);
        if (!en_error && en_variant)
        {
            GHashTable *en_table = unpack_translations(en_variant);
            GHashTableIter iter;
            gpointer key, value;
            g_hash_table_iter_init(&iter, p->translations);
            while (g_hash_table_iter_next(&iter, &key, &value))
            {
                const char *ks = (const char *)key;
                const char *vs = (const char *)value;
                const char *raw = strrchr(ks, '#');
                if (!raw || raw[1] == '\0')
                    continue;
                raw++;
                if (strcmp(vs, raw) != 0)
                    continue;
                const char *en_val = g_hash_table_lookup(en_table, ks);
                if (en_val && strcmp(en_val, raw) != 0)
                    g_hash_table_insert(p->translations,
                                        g_strdup(ks), g_strdup(en_val));
            }
            g_hash_table_destroy(en_table);
        }
        if (en_error)
            g_error_free(en_error);
    }
}

//To be used with cpdbGetAllTranslations only
char *cpdbGetChoiceTranslationFromTable(cpdb_printer_obj_t *p,
                               const char *option_name,
                               const char *choice_name,
                               const char *locale)
{
    char *name_key = NULL;
    char *choice_key = NULL;
    char *translation = NULL;

    if (p == NULL || option_name == NULL || choice_name == NULL || locale == NULL)
    {
        logwarn("Invalid parameters: cpdbGetChoiceTranslationFromTable()\n");
        return NULL;
    }

    if (p->locale != NULL && strcmp(p->locale, locale) == 0)
    {
        name_key = cpdbConcatSep(CPDB_OPT_PREFIX, option_name);
        choice_key = cpdbConcatSep(name_key, choice_name);
        translation = g_hash_table_lookup(p->translations, choice_key);
        free(name_key);
        free(choice_key);
        if (translation)
        {
            logdebug("Found translation=%s; for option=%s;choice=%s;locale=%s;printer=%s#%s;\n",
                        translation, option_name, choice_name, locale, 
                        p->id, p->backend_name);
            return g_strdup(translation);
        }
        else
        {
            return g_strdup(choice_name);
        }
    }
    else
    {
        logwarn("Locale does not exist in table. Use cpdbGetChoiceTranslation instead\n");
        return NULL;
    }
}

//To be used with cpdbGetAllTranslations only
char *cpdbGetOptionTranslationFromTable(cpdb_printer_obj_t *p,
                               const char *option_name,
                               const char *locale)
{
    char *name_key = NULL;
    char *translation = NULL;

    if (p == NULL || option_name == NULL || locale == NULL)
    {
        logwarn("Invalid parameters: cpdbGetOptionTranslationFromTable()\n");
        return NULL;
    }

    if (p->locale != NULL && strcmp(p->locale, locale) == 0)
    {
        name_key = cpdbConcatSep(CPDB_OPT_PREFIX, option_name);
        translation = g_hash_table_lookup(p->translations, name_key);
        free(name_key);
        if (translation)
        {
            logdebug("Found translation=%s; for option=%s;locale=%s;printer=%s#%s;\n",
                        translation, option_name, locale, p->id, p->backend_name);
            return g_strdup(translation);
        }
        else
        {
            return g_strdup(option_name);
        }
    }
    else
    {
        logwarn("Locale does not exist in table. Use cpdbGetOptionTranslation instead\n");
        return NULL;
    }
}

cpdb_media_t *cpdbGetMedia(cpdb_printer_obj_t *p,
                           const char *media)
{
    cpdb_options_t *opts;

    if (p == NULL || media == NULL)
    {
        logwarn("Invalid params: cpdbGetMedia()\n");
        return NULL;
    }

    opts = cpdbGetAllOptions(p);
    if (opts == NULL)
        return NULL;
    return (cpdb_media_t *) g_hash_table_lookup(opts->media, media);
}

int cpdbGetMediaSize(cpdb_printer_obj_t *p,
                     const char *media,
                     int *width,
                     int *length)
{    
    cpdb_media_t *m = cpdbGetMedia(p, media);
    if (m)
    {
        *width = m->width;
        *length = m->length;
        return 1;
    }

    return 0;
}

int cpdbGetMediaMargins(cpdb_printer_obj_t *p,
                        const char *media,
                        cpdb_margin_t **margins)
{
    int num_margins = 0;
    cpdb_media_t *m = cpdbGetMedia(p, media);

    if (m)
    {
        num_margins = m->num_margins;
        *margins = m->margins;
    }

    return num_margins;	
}

typedef struct {
    cpdb_printer_obj_t *p;
    cpdb_async_callback caller_cb;
    void *user_data;
} cpdb_async_details_obj_t;

void acquire_details_cb(PrintBackend *proxy,
                        GAsyncResult *res,
                        gpointer user_data)
{
    cpdb_async_details_obj_t *a = user_data;
    
    cpdb_printer_obj_t *p = a->p;
    cpdb_async_callback caller_cb = a->caller_cb;
    
    p->options = cpdbGetNewOptions();
    GError *error = NULL;
    int num_options, num_media;
    GVariant *var, *media_var;
    
    print_backend_call_get_all_options_finish (proxy,
                                               &num_options,
                                               &var,
                                               &num_media,
                                               &media_var,
                                               res,
                                               &error);
    if (error)
    {
        logerror("Error acquiring printer details for %s %s : %s\n",
                    p->id, p->backend_name, error->message);
        if (caller_cb)
            caller_cb(p, FALSE, a->user_data);
    }
    else
    {
        loginfo("Acquired %d options and %d media for %s %s\n",
                num_options, num_media, p->id, p->backend_name);
        unpack_options(num_options, var, num_media, media_var, p->options);
        if (caller_cb)
            caller_cb(p, TRUE, a->user_data);
    }
    
    free(a);
}

void cpdbAcquireDetails(cpdb_printer_obj_t *p,
                        cpdb_async_callback caller_cb,
                        void *user_data)
{
    if (p == NULL)
    {
        logwarn("Invalid parameters: cpdbAcquireDetails()\n");
        return;
    }

    if (p->options)
    {
        if (caller_cb)
            caller_cb(p, TRUE, user_data);
        return;
    }
    
    cpdb_async_details_obj_t *a = g_new0(cpdb_async_details_obj_t, 1);
    a->p = p;
    a->caller_cb = caller_cb;
    a->user_data = user_data;
    
    logdebug("Acquiring printer details for %s %s\n", p->id, p->backend_name);
    print_backend_call_get_all_options(p->backend_proxy,
                                       p->id, 
                                       NULL,
                                       (GAsyncReadyCallback) acquire_details_cb,
                                       a);
}


typedef struct {
    cpdb_printer_obj_t *p;
    char *locale;
    cpdb_async_callback caller_cb;
    void *user_data;
} cpdb_async_translations_obj_t;


static void acquire_translations_cb(PrintBackend *proxy,
                                    GAsyncResult *res,
                                    gpointer user_data)
{
    GError *error = NULL;
    GVariant *translations;

    cpdb_async_translations_obj_t *a = user_data;
    cpdb_printer_obj_t *p = a->p;

    print_backend_call_get_all_translations_finish(proxy, &translations,
                                                    res, &error);
    if (error)
    {
        logerror("Error getting printer translations for %s %s : %s\n",
                    p->id, p->backend_name, error->message);
        a->caller_cb(p, FALSE, a->user_data);
    }
    else
    {
        cpdbDeleteTranslations(p);
        p->locale = g_strdup(a->locale);
        p->translations = unpack_translations(translations);
        a->caller_cb(p, TRUE, a->user_data);
    }

    free(a->locale);
    free(a);
}

void cpdbAcquireTranslations(cpdb_printer_obj_t *p,
                             const char *locale,
                             cpdb_async_callback caller_cb,
                             void *user_data)
{
    if (p == NULL || locale == NULL)
    {
        logwarn("Invalid parameters: cpdbAcquireTranslations()\n");
        return;
    }

    if (p->locale != NULL && strcmp(locale, p->locale) == 0)
    {
        caller_cb(p, TRUE, user_data);
        return;
    }

    cpdb_async_translations_obj_t *a = g_new0(cpdb_async_translations_obj_t, 1);
    a->p = p;
    a->locale = g_strdup(locale);
    a->caller_cb = caller_cb;
    a->user_data = user_data;

    logdebug("Acquiring printer translations for %s %s\n",
                p->id, p->backend_name);
    print_backend_call_get_all_translations(p->backend_proxy,
                                            p->id,
                                            locale,
                                            NULL,
                                            (GAsyncReadyCallback) acquire_translations_cb,
                                            a);
}

/**
________________________________________________ cpdb_settings_t __________________________________________
**/
cpdb_settings_t *cpdbGetNewSettings()
{
    cpdb_settings_t *s = g_new0(cpdb_settings_t, 1);
    s->count = 0;
    s->table = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
    return s;
}

void cpdbCopySettings(const cpdb_settings_t *source,
                      cpdb_settings_t *dest)
{
    if (source == NULL || dest == NULL)
    {
        logwarn("Invalid params: cpdbCopySettings()\n");
        return;
    }

    GHashTableIter iter;
    g_hash_table_iter_init(&iter, source->table);
    gpointer key, value;
    while (g_hash_table_iter_next(&iter, &key, &value))
    {
        cpdbAddSetting(dest, (char *)key, (char *)value);
    }
}
void cpdbAddSetting(cpdb_settings_t *s, 
                    const char *name,
                    const char *val)
{
    if (s == NULL || name == NULL) 
    {
        logwarn("Invalid params: cpdbAddSettings()\n");
        return;
    }

    gboolean new_entry = g_hash_table_insert(s->table,
                                             g_strdup(name),
                                             g_strdup(val));
    if (new_entry)
        s->count++;
}

gboolean cpdbClearSetting(cpdb_settings_t *s, const char *name)
{
    if (s == NULL || name == NULL) 
    {
        logwarn("Invalid params: cpdbClearSetting()\n");
        return FALSE;
    }

    if (g_hash_table_contains(s->table, name))
    {
        g_hash_table_remove(s->table, name);
        s->count--;
        return TRUE;
    }
    else
    {
        return FALSE;
    }
}

GVariant *cpdbSerializeToGVariant(cpdb_settings_t *s)
{
    GVariantBuilder *builder;
    GVariant *variant;
    builder = g_variant_builder_new(G_VARIANT_TYPE("a(ss)"));

    GHashTableIter iter;
    g_hash_table_iter_init(&iter, s->table);

    gpointer key, value;
    for (int i = 0; i < s->count; i++)
    {
        g_hash_table_iter_next(&iter, &key, &value);
        g_variant_builder_add(builder, "(ss)", key, value);
    }

    if (s->count == 0)
        g_variant_builder_add(builder, "(ss)", "NA", "NA");

    variant = g_variant_new("a(ss)", builder);
    g_variant_builder_unref(builder);
    return variant;
}

void cpdbSaveSettingsToDisk(cpdb_settings_t *s)
{
    FILE *fp;
    char *conf_dir, *path;
    GHashTableIter iter;
    gpointer key, value;

    if ((conf_dir = cpdbGetUserConfDir()) == NULL)
    {
        logerror("Error saving settings to disk : Couldn't obtain user config dir\n");
        return;
    }
    path = cpdbConcatPath(conf_dir, CPDB_PRINT_SETTINGS_FILE);

    if ((fp = fopen(path, "w")) == NULL)
    {
        logerror("Error saving settings to disk : Couldn't open %s for writing\n",
                    path);
        return;
    }
    fprintf(fp, "%d\n", s->count);
    
    g_hash_table_iter_init(&iter, s->table);
    while (g_hash_table_iter_next(&iter, &key, &value))
    {
        fprintf(fp, "%s#%s#\n", (char *)key, (char *)value);
    }
    loginfo("Saved %d settings on disk to %s\n", s->count, path);

    fclose(fp);
    free(path);
    free(conf_dir);
}

cpdb_settings_t *cpdbReadSettingsFromDisk()
{
    FILE *fp;
    int count;
    char *name, *value, *conf_dir, *path;
    char buf[CPDB_BSIZE];
    cpdb_settings_t *s;

    s = cpdbGetNewSettings();

    if ((conf_dir = cpdbGetUserConfDir()) == NULL)
    {
        logerror("No previous settings found : Couldn't obtain user config dir\n");
        return s;
    }
    path = cpdbConcatPath(conf_dir, CPDB_PRINT_SETTINGS_FILE);

    if ((fp = fopen(path, "r")) == NULL)
    {
        loginfo("No previous settings found : Couldn't open %s for reading\n",
                    path);
        free(path);
        free(conf_dir);
        
        return s;
    }

    if (fscanf(fp, "%d\n", &count) == 0)
    {
        logerror("Error getting settings from disk : Couldn't parse %s\n",
                    path);
        fclose(fp);
        free(path);
        free(conf_dir);
        return s;
    }
    while (count--)
    {
        if (fgets(buf, sizeof(buf), fp) == NULL)
            break;
        name = strtok(buf, "#");
        value = strtok(NULL, "#");
        cpdbAddSetting(s, name, value);
    }
    loginfo("Retrievied %d settings from disk at %s\n", s->count, path);

    fclose(fp);
    free(path);
    free(conf_dir);
    return s;
}

void cpdbDeleteSettings(cpdb_settings_t *s)
{
    if (s == NULL)
        return;
    
    if (s->table)
        g_hash_table_destroy(s->table);
    
    free(s);
}
/**
________________________________________________ cpdb_options_t __________________________________________
**/
cpdb_options_t *cpdbGetNewOptions()
{
    cpdb_options_t *o = g_new0(cpdb_options_t, 1);
    o->count = 0;
    o->table = g_hash_table_new_full(g_str_hash,
                                     g_str_equal,
                                     g_free,
                                     (GDestroyNotify) cpdbDeleteOption);
    o->media_count = 0;
    o->media = g_hash_table_new_full(g_str_hash,
                                     g_str_equal,
                                     g_free,
                                     (GDestroyNotify) cpdbDeleteMedia);
    return o;
}

void cpdbDeleteOptions(cpdb_options_t *opts)
{
    if (opts == NULL)
        return;
    
    if (opts->table)
        g_hash_table_destroy(opts->table);
    if (opts->media)
        g_hash_table_destroy(opts->media);

    free(opts);
}

/**************cpdb_capabilities_t************************************/
cpdb_capabilities_t *cpdbGetNewCapabilities()
{
    cpdb_capabilities_t *c = g_new0(cpdb_capabilities_t, 1);
    c->count = 0;
    c->table = g_hash_table_new_full(g_str_hash,
                                     g_str_equal,
                                     g_free,
                                     (GDestroyNotify) cpdbDeleteCapability);
    c->media_count = 0;
    c->media = g_hash_table_new_full(g_str_hash,
                                      g_str_equal,
                                      g_free,
                                      (GDestroyNotify) cpdbDeleteCapabilityMedia);
    return c;
}

void cpdbDeleteCapabilities(cpdb_capabilities_t *caps)
{
    if (caps == NULL)
        return;

    if (caps->table)
        g_hash_table_destroy(caps->table);
    if (caps->media)
        g_hash_table_destroy(caps->media);
    free(caps);
}

void cpdbDeleteCapability(cpdb_capability_t *cap)
{
    if (cap == NULL)
        return;

    if (cap->option_name)
        free(cap->option_name);
    if (cap->human_readable_name)
        free(cap->human_readable_name);
    if (cap->group_name)
        free(cap->group_name);
    if (cap->human_readable_group)
        free(cap->human_readable_group);
    if (cap->supported_values)
    {
        for (int i = 0; i < cap->num_supported; i++)
            free(cap->supported_values[i]);
        free(cap->supported_values);
    }
    if (cap->human_readable_choices)
    {
        for (int i = 0; i < cap->num_supported; i++)
            free(cap->human_readable_choices[i]);
        free(cap->human_readable_choices);
    }
    free(cap->choice_qualities);
    if (cap->default_value)
        free(cap->default_value);

    free(cap);
}

/**************cpdb_option_t************************************/

void cpdbDeleteOption(cpdb_option_t *opt)
{
    if (opt == NULL)
        return;
    
    if (opt->option_name)
        free(opt->option_name);
    if (opt->group_name)
        free(opt->group_name);
    if (opt->supported_values)
    {
        for (int i = 0; i < opt->num_supported; i++)
            free(opt->supported_values[i]);
        free(opt->supported_values);
    }
    if (opt->default_value)
        free(opt->default_value);

    free(opt);
}

/**************cpdb_option_t************************************/

void cpdbDeleteMedia(cpdb_media_t *media)
{
    if (media == NULL)
        return;
    
    if (media->name)
        free(media->name);
    if (media->margins)
        free(media->margins);
    
    free(media);
}

void cpdbDeleteCapabilityMedia(cpdb_capability_media_t *media)
{
    if (media == NULL)
        return;

    if (media->name)
        free(media->name);
    if (media->human_readable_name)
        free(media->human_readable_name);
    if (media->margins)
        free(media->margins);

    free(media);
}

/**************cpdb_option_t -> cpdb_capability_t conversion********************/

static cpdb_capabilities_t *options_to_capabilities(cpdb_options_t *opts)
{
    cpdb_capabilities_t *caps = cpdbGetNewCapabilities();

    GHashTableIter iter;
    gpointer key, value;

    g_hash_table_iter_init(&iter, opts->table);
    while (g_hash_table_iter_next(&iter, &key, &value))
    {
        cpdb_option_t *opt = (cpdb_option_t *)value;
        cpdb_capability_t *cap = g_new0(cpdb_capability_t, 1);
        cap->option_name = g_strdup(opt->option_name);
        /* No locale-aware translation available from the old GetAllOptions
         * path; echo raw name as best-effort human-readable fallback. */
        cap->human_readable_name = g_strdup(opt->option_name);
        cap->group_name = g_strdup(opt->group_name);
        cap->human_readable_group = g_strdup(opt->group_name);
        cap->type = CPDB_CAP_UNKNOWN;
        cap->default_value = g_strdup(opt->default_value);
        cap->num_supported = opt->num_supported;
        cap->supported_values = cpdbNewCStringArray(cap->num_supported);
        cap->human_readable_choices = cpdbNewCStringArray(cap->num_supported);
        cap->choice_qualities = g_new0(cpdb_translation_quality_t, cap->num_supported);
        for (int j = 0; j < cap->num_supported; j++)
        {
            cap->supported_values[j] = g_strdup(opt->supported_values[j]);
            cap->human_readable_choices[j] = g_strdup(opt->supported_values[j]);
            cap->choice_qualities[j] = CPDB_TR_NONE;
        }
        cap->name_quality = CPDB_TR_NONE;
        cap->group_quality = CPDB_TR_NONE;
        cap->range_lower = 0;
        cap->range_upper = 0;
        g_hash_table_insert(caps->table, g_strdup(cap->option_name), cap);
        caps->count++;
    }

    g_hash_table_iter_init(&iter, opts->media);
    while (g_hash_table_iter_next(&iter, &key, &value))
    {
        cpdb_media_t *m = (cpdb_media_t *)value;
        cpdb_capability_media_t *cm = g_new0(cpdb_capability_media_t, 1);
        cm->name = g_strdup(m->name);
        cm->human_readable_name = g_strdup(m->name);
        cm->width = m->width;
        cm->length = m->length;
        cm->num_margins = m->num_margins;
        cm->margins = g_new0(cpdb_margin_t, cm->num_margins);
        for (int j = 0; j < cm->num_margins; j++)
            cm->margins[j] = m->margins[j];
        g_hash_table_insert(caps->media, g_strdup(cm->name), cm);
        caps->media_count++;
    }

    return caps;
}

/**
 * ________________________________utility functions__________________________
 */

void unpack_options(int num_options,
                       GVariant *opts_var,
                       int num_media,
                       GVariant *media_var,
                       cpdb_options_t *options)
{
    cpdb_option_t *opt;
    cpdb_media_t *media;
    int i, j, num, width, length, l, r, t, b;
    GVariantIter *iter, *sub_iter;
    char *str, *name, *def, *group;

    /* Turn the backend's option and media variants into cpdb_options_t.
     *
     * Wire format:
     *   options: a(sssia(s))    (name, group, default, num_choices, choices)
     *   media:   a(siiia(iiii)) (name, width, length, num_margins, margins)
     *
     * The counts claimed by the backend are clamped to the number of children
     * actually sent, so a malformed reply can never make us read past the
     * array. */
    options->count = num_options;
    g_variant_get(opts_var, "a(sssia(s))", &iter);
    i = 0;
    while (g_variant_iter_loop(iter, "(sssia(s))",
                               &name, &group, &def, &num, &sub_iter))
    {
        if (i >= num_options)
        {
            logwarn("array of options contains more than expected amount");
            g_free(name);
            g_free(group);
            g_free(def);
            g_variant_iter_free(sub_iter);
            break;
        }

        opt = g_new0(cpdb_option_t, 1);
        logdebug("name=%s;\n", name);
        opt->option_name = g_strdup(name);
        logdebug("group=%s;\n", group);
        opt->group_name = g_strdup(group);
        logdebug("default=%s;\n", def);
        opt->default_value = g_strdup(def);
        num = CLAMP(num, 0, (int)g_variant_iter_n_children(sub_iter));
        logdebug("num_choices=%d;\n", num);
        opt->num_supported = num;
        logdebug("choices:\n");
        opt->supported_values = cpdbNewCStringArray(num);

        j = 0;
        while (g_variant_iter_loop(sub_iter, "(s)", &str))
        {
            if (j >= num)
            {
                logwarn("array of values contains more than expected amount");
                g_free(str);
                break;
            }

            logdebug("  %s;\n", str);
            opt->supported_values[j] = g_strdup(str);
            j++;
        }
        g_hash_table_insert(options->table, g_strdup(opt->option_name), opt);
        i++;
    }
    g_variant_iter_free(iter);

    /* Media entries use the same defensive clamping as the options above. */
    options->media_count = num_media;
    g_variant_get(media_var, "a(siiia(iiii))", &iter);
    i = 0;
    while (g_variant_iter_loop(iter, "(siiia(iiii))",
                               &name, &width, &length, &num, &sub_iter))
    {
        if (i >= num_media)
        {
            logwarn("array of media contains more than expected amount");
            g_free(name);
            g_variant_iter_free(sub_iter);
            break;
        }

        media = g_new0(cpdb_media_t, 1);
        logdebug("name=%s;\n", name);
        media->name = g_strdup(name);
        logdebug("width=%d;\n", width);
        media->width = width;
        logdebug("length=%d;\n", length);
        media->length = length;
        num = CLAMP(num, 0, (int)g_variant_iter_n_children(sub_iter));
        logdebug("num_margins=%d;\n", num);
        media->num_margins = num;
        media->margins = g_new0(cpdb_margin_t, num);

        j = 0;
        while (g_variant_iter_loop(sub_iter, "(iiii)", &l, &r, &t, &b))
        {
            if (j >= num)
            {
                logwarn("array of margins contains more than expected amount");
                break;
            }

            logdebug("    %d,%d,%d,%d;\n", l, r, t, b);
            media->margins[j].left = l;
            media->margins[j].right = r;
            media->margins[j].top = t; 
            media->margins[j].bottom = b;
            j++;
        }
        g_hash_table_insert(options->media, g_strdup(media->name), media);
        i++;
    }
    g_variant_iter_free(iter);
}

void unpack_capabilities(int num_capabilities,
                           GVariant *caps_var,
                           int num_media,
                           GVariant *media_var,
                           cpdb_capabilities_t *capabilities)
{
    cpdb_capability_t *cap;
    cpdb_capability_media_t *media;
    int i, j, num, width, length, l, r, t, b, type, range_lower, range_upper;
    GVariantIter *iter, *sub_iter;
    char *str, *name, *human_name, *group, *human_group, *def, *choice_label;
    char *media_human_name;

    /* Turn the backend's capability and media variants into
     * cpdb_capabilities_t.
     *
     * Wire format:
     *   capabilities: a(ssssisia(ss)ii)
     *     (name, human name, group, human group, type, default,
     *      num_choices, choices, range lower, range upper)
     *   media: a(ssiiia(iiii))
     *     (name, human name, width, length, num_margins, margins)
     *
     * As in unpack_options(), the claimed counts are clamped to what was
     * really sent. The human-readable strings come from the backend and may
     * be empty when no translation is available. */
    capabilities->count = num_capabilities;
    g_variant_get(caps_var, "a(ssssisia(ss)ii)", &iter);
    i = 0;
    while (g_variant_iter_loop(iter, "(ssssisia(ss)ii)",
                               &name, &human_name, &group, &human_group,
                               &type, &def, &num, &sub_iter,
                               &range_lower, &range_upper))
    {
        if (i >= num_capabilities)
        {
            logwarn("array of capabilities contains more than expected amount");
            g_free(name);
            g_free(human_name);
            g_free(group);
            g_free(human_group);
            g_free(def);
            g_variant_iter_free(sub_iter);
            break;
        }

        cap = g_new0(cpdb_capability_t, 1);
        logdebug("name=%s;\n", name);
        cap->option_name = g_strdup(name);
        logdebug("human_name=%s;\n", human_name);
        cap->human_readable_name = g_strdup(human_name);
        logdebug("group=%s;\n", group);
        cap->group_name = g_strdup(group);
        logdebug("human_group=%s;\n", human_group);
        cap->human_readable_group = g_strdup(human_group);
        logdebug("type=%d;\n", type);
        cap->type = type;
        logdebug("default=%s;\n", def);
        cap->default_value = g_strdup(def);
        num = CLAMP(num, 0, (int)g_variant_iter_n_children(sub_iter));
        logdebug("num_choices=%d;\n", num);
        cap->num_supported = num;
        logdebug("range_lower=%d; range_upper=%d;\n", range_lower, range_upper);
        cap->range_lower = range_lower;
        cap->range_upper = range_upper;
        logdebug("choices:\n");
        cap->supported_values = cpdbNewCStringArray(num);
        cap->human_readable_choices = cpdbNewCStringArray(num);
        cap->choice_qualities = g_new0(cpdb_translation_quality_t, num);

        j = 0;
        while (g_variant_iter_loop(sub_iter, "(ss)", &str, &choice_label))
        {
            if (j >= num)
            {
                logwarn("array of values contains more than expected amount");
                g_free(str);
                g_free(choice_label);
                break;
            }

            logdebug("  %s / %s;\n", str, choice_label);
            cap->supported_values[j] = g_strdup(str);
            cap->human_readable_choices[j] = g_strdup(choice_label);
            j++;
        }
        g_hash_table_insert(capabilities->table, g_strdup(cap->option_name), cap);
        i++;
    }
    g_variant_iter_free(iter);

    /* Media entries use the same defensive clamping as the capabilities. */
    capabilities->media_count = num_media;
    g_variant_get(media_var, "a(ssiiia(iiii))", &iter);
    i = 0;
    while (g_variant_iter_loop(iter, "(ssiiia(iiii))",
                               &name, &media_human_name, &width, &length, &num, &sub_iter))
    {
        if (i >= num_media)
        {
            logwarn("array of media contains more than expected amount");
            g_free(name);
            g_free(media_human_name);
            g_variant_iter_free(sub_iter);
            break;
        }

        media = g_new0(cpdb_capability_media_t, 1);
        logdebug("name=%s;\n", name);
        media->name = g_strdup(name);
        logdebug("human_name=%s;\n", media_human_name);
        media->human_readable_name = g_strdup(media_human_name);
        logdebug("width=%d;\n", width);
        media->width = width;
        logdebug("length=%d;\n", length);
        media->length = length;
        num = CLAMP(num, 0, (int)g_variant_iter_n_children(sub_iter));
        logdebug("num_margins=%d;\n", num);
        media->num_margins = num;
        media->margins = g_new0(cpdb_margin_t, num);

        j = 0;
        while (g_variant_iter_loop(sub_iter, "(iiii)", &l, &r, &t, &b))
        {
            if (j >= num)
            {
                logwarn("array of margins contains more than expected amount");
                break;
            }

            logdebug("    %d,%d,%d,%d;\n", l, r, t, b);
            media->margins[j].left = l;
            media->margins[j].right = r;
            media->margins[j].top = t;
            media->margins[j].bottom = b;
            j++;
        }
        g_hash_table_insert(capabilities->media, g_strdup(media->name), media);
        i++;
    }
    g_variant_iter_free(iter);
}

static GHashTable *unpack_translations (GVariant *variant)
{
    GVariantIter iter;
    gchar *key, *value;
    GHashTable *translations;

    translations = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
    g_variant_iter_init(&iter, variant);
    while (g_variant_iter_loop(&iter, CPDB_TL_ARGS, &key, &value))
    {
        logdebug("Fetched translation '%s' : '%s'\n", key, value);
        g_hash_table_insert(translations,
                            g_strdup(key), g_strdup(value));
    }

    return translations;
}


/************************************************************************************************/
