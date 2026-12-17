#include <stdio.h>
#include <cpdb/frontend.h>

static GMainLoop *loop;
static PrintBackend *skeleton;
static gboolean expose_printer = TRUE;

static gboolean connect_done, connect_status;
static gboolean refresh_done, refresh_status;
static gboolean hide_done, hide_status;
static gboolean state_done, state_status;
static gboolean last_remote_visible = TRUE;

static void connect_done_cb(cpdb_frontend_obj_t *f, int status, void *user_data)
{
    connect_done = TRUE;
    connect_status = status;
    g_main_loop_quit(loop);
}

static gboolean on_timeout(gpointer user_data)
{
    puts("FAIL timeout");
    g_main_loop_quit(loop);
    return G_SOURCE_CONTINUE;
}

static void run_loop(void)
{
    guint id = g_timeout_add_seconds(10, on_timeout, NULL);
    g_main_loop_run(loop);
    g_source_remove(id);
}

/* ------------------------------ fake backend ------------------------------ */

static gboolean on_get_all_printers(PrintBackend *object,
                                    GDBusMethodInvocation *invocation,
                                    gpointer user_data)
{
    GVariantBuilder builder;
    int num_printers = 0;

    g_variant_builder_init(&builder, G_VARIANT_TYPE("a(v)"));
    if (expose_printer)
    {
        g_variant_builder_add(&builder, "(v)",
            g_variant_new("(sssssbss)", "p1", "p1", "Info", "Room",
                          "Make", TRUE, "idle", "TEST"));
        num_printers = 1;
    }

    print_backend_complete_get_all_printers(object, invocation, num_printers,
                                            g_variant_builder_end(&builder));
    return TRUE;
}

static gboolean on_do_listing(PrintBackend *object,
                              GDBusMethodInvocation *invocation,
                              gboolean is_listed,
                              gpointer user_data)
{
    print_backend_complete_do_listing(object, invocation);
    return TRUE;
}

static gboolean on_show_remote(PrintBackend *object,
                               GDBusMethodInvocation *invocation,
                               gboolean is_visible,
                               gpointer user_data)
{
    last_remote_visible = is_visible;
    print_backend_complete_show_remote_printers(object, invocation);
    return TRUE;
}

static gboolean on_is_accepting_jobs(PrintBackend *object,
                                     GDBusMethodInvocation *invocation,
                                     const gchar *printer_id,
                                     gpointer user_data)
{
    print_backend_complete_is_accepting_jobs(object, invocation, TRUE);
    return TRUE;
}

static gboolean on_get_printer_state(PrintBackend *object,
                                     GDBusMethodInvocation *invocation,
                                     const gchar *printer_id,
                                     gpointer user_data)
{
    print_backend_complete_get_printer_state(object, invocation, "idle");
    return TRUE;
}

static void on_bus_acquired(GDBusConnection *connection,
                            const gchar *name,
                            gpointer user_data)
{
    GError *error = NULL;

    skeleton = print_backend_skeleton_new();
    g_signal_connect(skeleton, "handle-get-all-printers",
                     G_CALLBACK(on_get_all_printers), NULL);
    g_signal_connect(skeleton, "handle-do-listing",
                     G_CALLBACK(on_do_listing), NULL);
    g_signal_connect(skeleton, "handle-show-remote-printers",
                     G_CALLBACK(on_show_remote), NULL);
    g_signal_connect(skeleton, "handle-is-accepting-jobs",
                     G_CALLBACK(on_is_accepting_jobs), NULL);
    g_signal_connect(skeleton, "handle-get-printer-state",
                     G_CALLBACK(on_get_printer_state), NULL);
    if (!g_dbus_interface_skeleton_export(G_DBUS_INTERFACE_SKELETON(skeleton),
                                         connection, CPDB_BACKEND_OBJ_PATH,
                                         &error))
    {
        printf("FAIL exporting fake backend: %s\n", error->message);
        g_error_free(error);
        g_main_loop_quit(loop);
    }
}

static void on_name_acquired(GDBusConnection *connection,
                             const gchar *name,
                             gpointer user_data)
{
    cpdb_frontend_obj_t *f = user_data;

    cpdbConnectToDBusAsync(f, connect_done_cb, NULL);
}

static void hide_done_cb(cpdb_frontend_obj_t *f, int status, void *user_data)
{
    hide_done = TRUE;
    hide_status = status;
    g_main_loop_quit(loop);
}

static void state_done_cb(cpdb_printer_obj_t *p, int status, void *user_data)
{
    state_done = TRUE;
    state_status = status;
    g_main_loop_quit(loop);
}

static void refresh_done_cb(cpdb_frontend_obj_t *f, int status, void *user_data)
{
    refresh_done = TRUE;
    refresh_status = status;
    g_main_loop_quit(loop);
}

int main(void)
{
    cpdb_frontend_obj_t *f;
    cpdb_printer_obj_t *p;
    guint owner_id;
    int fail = 0;

    cpdbInit();
    f = cpdbGetNewFrontendObj(NULL);
    cpdbIgnoreLastSavedSettings(f);

    loop = g_main_loop_new(NULL, FALSE);
    owner_id = g_bus_own_name(G_BUS_TYPE_SESSION, CPDB_BACKEND_PREFIX "TEST",
                             G_BUS_NAME_OWNER_FLAGS_NONE,
                             on_bus_acquired, on_name_acquired, NULL, f, NULL);

    /* connect + activate + list */
    run_loop();
    if (!connect_done || !connect_status)
    {
        puts("FAIL async connect/activation did not succeed");
        fail = 1;
    }
    else
        puts("PASS async connect/activation succeeded");

    p = cpdbFindPrinterObj(f, "p1", "TEST");
    if (p == NULL)
    {
        puts("FAIL async activation did not add p1");
        fail = 1;
    }
    else
        puts("PASS async activation listed p1");

    if (!fail)
    {
        cpdbIsAcceptingJobsAsync(p, state_done_cb, NULL);
        run_loop();
        if (!state_done || !state_status || !p->accepting_jobs)
        {
            puts("FAIL async is-accepting-jobs");
            fail = 1;
        }
        else
            puts("PASS async is-accepting-jobs");

        cpdbGetStateAsync(p, state_done_cb, NULL);
        run_loop();
        if (!state_done || !state_status || p->state == NULL
            || strcmp(p->state, "idle") != 0)
        {
            puts("FAIL async get-state");
            fail = 1;
        }
        else
            puts("PASS async get-state");

        cpdbHideRemotePrintersAsync(f, hide_done_cb, NULL);
        run_loop();
        if (!hide_done || !hide_status || last_remote_visible)
        {
            puts("FAIL async hide remote printers");
            fail = 1;
        }
        else
            puts("PASS async hide remote printers");

        cpdbUnhideRemotePrintersAsync(f, hide_done_cb, NULL);
        run_loop();
        if (!hide_done || !hide_status || !last_remote_visible)
        {
            puts("FAIL async unhide remote printers");
            fail = 1;
        }
        else
            puts("PASS async unhide remote printers");

        /* refresh: the backend stops reporting p1 */
        expose_printer = FALSE;
        cpdbRefreshPrinterListAsync(f, "TEST", refresh_done_cb, NULL);
        run_loop();
        if (!refresh_done || !refresh_status)
        {
            puts("FAIL async refresh did not succeed");
            fail = 1;
        }
        else
            puts("PASS async refresh succeeded");

        if (f->num_printers != 0)
        {
            printf("FAIL async refresh left %d printers\n", f->num_printers);
            fail = 1;
        }
        else
            puts("PASS async refresh removed p1");
    }

    /* Drop the fake backend before cleanup: disconnecting makes a blocking
     * doListing call which an in-process backend cannot answer while the
     * main loop is not running. */
    g_hash_table_remove(f->backend, "TEST");
    f->num_backends--;

    cpdbDeleteFrontendObj(f);
    g_bus_unown_name(owner_id);
    if (skeleton != NULL)
    {
        g_dbus_interface_skeleton_unexport(G_DBUS_INTERFACE_SKELETON(skeleton));
        g_object_unref(skeleton);
    }
    g_main_loop_unref(loop);

    return fail;
}
