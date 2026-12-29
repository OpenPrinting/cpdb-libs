#include <stdio.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <poll.h>
#include <cpdb/frontend.h>

static GMainLoop *loop;
static PrintBackend *skeleton;
static gboolean expose_printer = TRUE;
static char *fake_socket_path;
static char *temp_dir;

static gboolean connect_done, connect_status;
static gboolean refresh_done, refresh_status;
static gboolean hide_done, hide_status;
static gboolean state_done, state_status;
static gboolean tr_done, tr_status;
static char *tr_result;
static gboolean sockprint_done, sockprint_status;
static char *sockprint_jobid, *sockprint_socket;
static gboolean fileprint_done, fileprint_status;
static char *fileprint_jobid;
static gboolean caps_done, caps_status;
static cpdb_capabilities_t *caps_result;
static gboolean quality_done, quality_status;
static char *quality_result;
static cpdb_translation_quality_t quality_result_value;
static gboolean last_remote_visible = TRUE, last_temporary_visible = TRUE;

static void connect_done_cb(cpdb_frontend_obj_t *f, int status, void *user_data);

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

static gboolean on_show_temporary(PrintBackend *object,
                                  GDBusMethodInvocation *invocation,
                                  gboolean is_visible,
                                  gpointer user_data)
{
    last_temporary_visible = is_visible;
    print_backend_complete_show_temporary_printers(object, invocation);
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

/* Only "en" has a usable translation, to exercise the locale ladder */
static const char *translation_for(const char *locale)
{
    return strcmp(locale, "en") == 0 ? "Translated-en" : "";
}

static gboolean fail_print_socket;
static gboolean fail_translation;

static gboolean on_get_option_translation(PrintBackend *object,
                                          GDBusMethodInvocation *invocation,
                                          const gchar *printer_id,
                                          const gchar *option_name,
                                          const gchar *locale,
                                          gpointer user_data)
{
    if (fail_translation)
    {
        g_dbus_method_invocation_return_error(invocation, G_DBUS_ERROR,
                                              G_DBUS_ERROR_FAILED,
                                              "forced translation failure");
        return TRUE;
    }

    print_backend_complete_get_option_translation(object, invocation,
                                                  translation_for(locale));
    return TRUE;
}

static gboolean on_get_choice_translation(PrintBackend *object,
                                          GDBusMethodInvocation *invocation,
                                          const gchar *printer_id,
                                          const gchar *option_name,
                                          const gchar *choice_name,
                                          const gchar *locale,
                                          gpointer user_data)
{
    if (fail_translation)
    {
        g_dbus_method_invocation_return_error(invocation, G_DBUS_ERROR,
                                              G_DBUS_ERROR_FAILED,
                                              "forced translation failure");
        return TRUE;
    }

    print_backend_complete_get_choice_translation(object, invocation,
                                                  translation_for(locale));
    return TRUE;
}

static gboolean on_get_group_translation(PrintBackend *object,
                                         GDBusMethodInvocation *invocation,
                                         const gchar *printer_id,
                                         const gchar *group_name,
                                         const gchar *locale,
                                         gpointer user_data)
{
    if (fail_translation)
    {
        g_dbus_method_invocation_return_error(invocation, G_DBUS_ERROR,
                                              G_DBUS_ERROR_FAILED,
                                              "forced translation failure");
        return TRUE;
    }

    print_backend_complete_get_group_translation(object, invocation,
                                                 translation_for(locale));
    return TRUE;
}

static gboolean on_get_all_capabilities(PrintBackend *object,
                                        GDBusMethodInvocation *invocation,
                                        const gchar *printer_id,
                                        const gchar *locale,
                                        gpointer user_data)
{
    print_backend_complete_get_all_capabilities(object, invocation, 1,
        g_variant_new_parsed("[('media-type', 'Media Type', 'media', 'Media', 3, "
                             "'plain', 1, [('plain', 'Plain')], 0, 0)]"),
        1,
        g_variant_new_parsed("[('a4', 'A4', 21000, 29700, 1, [(1, 2, 3, 4)])]"));
    return TRUE;
}

static gboolean on_print_socket(PrintBackend *object,
                                GDBusMethodInvocation *invocation,
                                const gchar *printer_id,
                                gint num_settings,
                                GVariant *settings,
                                const gchar *title,
                                gpointer user_data)
{
    if (fail_print_socket)
    {
        g_dbus_method_invocation_return_error(invocation, G_DBUS_ERROR,
                                              G_DBUS_ERROR_FAILED,
                                              "forced print failure");
        return TRUE;
    }

    print_backend_complete_print_socket(object, invocation, "job1",
                                        fake_socket_path);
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
    g_signal_connect(skeleton, "handle-show-temporary-printers",
                     G_CALLBACK(on_show_temporary), NULL);
    g_signal_connect(skeleton, "handle-is-accepting-jobs",
                     G_CALLBACK(on_is_accepting_jobs), NULL);
    g_signal_connect(skeleton, "handle-get-printer-state",
                     G_CALLBACK(on_get_printer_state), NULL);
    g_signal_connect(skeleton, "handle-get-option-translation",
                     G_CALLBACK(on_get_option_translation), NULL);
    g_signal_connect(skeleton, "handle-get-choice-translation",
                     G_CALLBACK(on_get_choice_translation), NULL);
    g_signal_connect(skeleton, "handle-get-group-translation",
                     G_CALLBACK(on_get_group_translation), NULL);
    g_signal_connect(skeleton, "handle-print-socket",
                     G_CALLBACK(on_print_socket), NULL);
    g_signal_connect(skeleton, "handle-get-all-capabilities",
                     G_CALLBACK(on_get_all_capabilities), NULL);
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

/* ------------------------------- callbacks -------------------------------- */

static void connect_done_cb(cpdb_frontend_obj_t *f, int status, void *user_data)
{
    connect_done = TRUE;
    connect_status = status;
    g_main_loop_quit(loop);
}

static void refresh_done_cb(cpdb_frontend_obj_t *f, int status, void *user_data)
{
    refresh_done = TRUE;
    refresh_status = status;
    g_main_loop_quit(loop);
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

static void translation_done_cb(cpdb_printer_obj_t *p, int status,
                               const char *result, void *user_data)
{
    tr_done = TRUE;
    tr_status = status;
    g_free(tr_result);
    tr_result = g_strdup(result);
    g_main_loop_quit(loop);
}

static void socket_print_done_cb(cpdb_printer_obj_t *p, int fd, const char *jobid,
                                 const char *socket_path, void *user_data)
{
    sockprint_done = TRUE;
    sockprint_status = (jobid != NULL && socket_path != NULL);
    g_free(sockprint_jobid);
    g_free(sockprint_socket);
    sockprint_jobid = g_strdup(jobid);
    sockprint_socket = g_strdup(socket_path);
    if (fd >= 0)
        close(fd);
    g_main_loop_quit(loop);
}

static void caps_done_cb(cpdb_printer_obj_t *p, int status,
                         cpdb_capabilities_t *caps, void *user_data)
{
    caps_done = TRUE;
    caps_status = status;
    if (caps_result)
        cpdbDeleteCapabilities(caps_result);
    caps_result = caps;
    g_main_loop_quit(loop);
}

static void quality_done_cb(cpdb_printer_obj_t *p, int status, const char *result,
                            cpdb_translation_quality_t quality, void *user_data)
{
    quality_done = TRUE;
    quality_status = status;
    g_free(quality_result);
    quality_result = g_strdup(result);
    quality_result_value = quality;
    g_main_loop_quit(loop);
}

static void file_print_done_cb(cpdb_printer_obj_t *p, int status,
                              const char *jobid, void *user_data)
{
    fileprint_done = TRUE;
    fileprint_status = status;
    g_free(fileprint_jobid);
    fileprint_jobid = g_strdup(jobid);
    g_main_loop_quit(loop);
}

/* ---------------------------- socket data sink ---------------------------- */

typedef struct
{
    int listen_fd;
    GThread *thread;
    GString *received;
} socket_reader_t;

static gpointer socket_reader_thread(gpointer data)
{
    socket_reader_t *sr = data;
    char buf[256];
    ssize_t n;
    struct pollfd pfd = { .fd = sr->listen_fd, .events = POLLIN };
    int cfd;

    /* Bounded wait: if the print never connects, the test must fail instead
     * of wedging g_thread_join() forever. */
    if (poll(&pfd, 1, 10000) <= 0 || !(pfd.revents & POLLIN))
        return NULL;

    cfd = accept(sr->listen_fd, NULL, NULL);
    if (cfd < 0)
        return NULL;
    while ((n = read(cfd, buf, sizeof(buf))) > 0)
        g_string_append_len(sr->received, buf, n);
    close(cfd);
    return NULL;
}

static socket_reader_t *socket_reader_start(void)
{
    socket_reader_t *sr = g_new0(socket_reader_t, 1);
    struct sockaddr_un addr;

    sr->received = g_string_new(NULL);
    sr->listen_fd = socket(AF_UNIX, SOCK_STREAM, 0);

    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    g_snprintf(addr.sun_path, sizeof(addr.sun_path),
               "%s/socket", temp_dir);
    unlink(addr.sun_path);
    g_assert(bind(sr->listen_fd, (struct sockaddr *) &addr, sizeof(addr)) == 0);
    g_assert(listen(sr->listen_fd, 1) == 0);

    g_free(fake_socket_path);
    fake_socket_path = g_strdup(addr.sun_path);
    sr->thread = g_thread_new("socket-reader", socket_reader_thread, sr);
    return sr;
}

static char *socket_reader_stop(socket_reader_t *sr)
{
    char *received;

    g_thread_join(sr->thread);
    close(sr->listen_fd);
    unlink(fake_socket_path);
    received = g_string_free(sr->received, FALSE);
    g_free(sr);
    return received;
}

int main(void)
{
    cpdb_frontend_obj_t *f;
    cpdb_printer_obj_t *p;
    socket_reader_t *sr;
    char *received;
    char *print_path;
    GError *error = NULL;
    guint owner_id;
    int fail = 0;
    const char *print_content = "hello async print\n";

    cpdbInit();
    f = cpdbGetNewFrontendObj(NULL);
    cpdbIgnoreLastSavedSettings(f);

    temp_dir = g_dir_make_tmp("cpdb-test-XXXXXX", &error);
    g_assert_no_error(error);
    print_path = g_build_filename(temp_dir, "print-data.txt", NULL);
    fake_socket_path = g_build_filename(temp_dir, "fake.sock", NULL);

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
        /* printer state */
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

        /* translation ladder: de_DE -> de -> en */
        cpdbGetOptionTranslationAsync(p, "PageSize", "de_DE",
                                      translation_done_cb, NULL);
        run_loop();
        if (!tr_done || !tr_status || tr_result == NULL
            || strcmp(tr_result, "Translated-en") != 0)
        {
            printf("FAIL async option translation (got '%s')\n",
                   tr_result ? tr_result : "(null)");
            fail = 1;
        }
        else
            puts("PASS async option translation ladder");

        cpdbGetChoiceTranslationAsync(p, "PageSize", "A4", "de_DE",
                                      translation_done_cb, NULL);
        run_loop();
        if (!tr_done || !tr_status || tr_result == NULL
            || strcmp(tr_result, "Translated-en") != 0)
        {
            puts("FAIL async choice translation");
            fail = 1;
        }
        else
            puts("PASS async choice translation");

        cpdbGetGroupTranslationAsync(p, "General", "de_DE",
                                     translation_done_cb, NULL);
        run_loop();
        if (!tr_done || !tr_status || tr_result == NULL
            || strcmp(tr_result, "Translated-en") != 0)
        {
            puts("FAIL async group translation");
            fail = 1;
        }
        else
            puts("PASS async group translation");

        /* a printer with no backend must still invoke the callback */
        cpdb_printer_obj_t *unattached = cpdbGetNewPrinterObj();
        unattached->id = g_strdup("unattached");
        unattached->backend_name = g_strdup("TEST");
        cpdbGetOptionTranslationAsync(unattached, "PageSize", "de_DE",
                                      translation_done_cb, NULL);
        if (!tr_done || tr_status)
        {
            puts("FAIL async translation on unattached printer");
            fail = 1;
        }
        else
            puts("PASS async translation on unattached printer");
        cpdbDeletePrinterObj(unattached);

        /* hide/unhide remote printers */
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

        /* print socket */
        cpdbPrintSocketAsync(p, "test job", socket_print_done_cb, NULL);
        run_loop();
        if (!sockprint_done || !sockprint_status
            || sockprint_jobid == NULL || strcmp(sockprint_jobid, "job1") != 0)
        {
            puts("FAIL async print socket");
            fail = 1;
        }
        else
            puts("PASS async print socket");

        /* a failing backend must still call back, with no job ID */
        fail_print_socket = TRUE;
        sockprint_done = FALSE;
        sockprint_status = FALSE;
        g_free(sockprint_jobid);
        g_free(sockprint_socket);
        sockprint_jobid = NULL;
        sockprint_socket = NULL;
        cpdbPrintSocketAsync(p, "failing job", socket_print_done_cb, NULL);
        run_loop();
        if (!sockprint_done || sockprint_status || sockprint_jobid != NULL)
        {
            puts("FAIL async print socket error callback");
            fail = 1;
        }
        else
            puts("PASS async print socket error callback");
        fail_print_socket = FALSE;

        /* the same for a failing backend: the ladder falls back to the raw
         * name, but the callback must still be invoked */
        fail_translation = TRUE;
        tr_done = FALSE;
        tr_status = FALSE;
        cpdbGetOptionTranslationAsync(p, "PageSize", "de_DE",
                                      translation_done_cb, NULL);
        run_loop();
        if (!tr_done || !tr_status || tr_result == NULL
            || strcmp(tr_result, "PageSize") != 0)
        {
            printf("FAIL async translation error fallback (got '%s')\n",
                   tr_result ? tr_result : "(null)");
            fail = 1;
        }
        else
            puts("PASS async translation error fallback");
        fail_translation = FALSE;

        /* capabilities, including the locale ladder de_DE -> de -> en */
        cpdbGetAllCapabilitiesAsync(p, "de_DE", caps_done_cb, NULL);
        run_loop();
        if (!caps_done || !caps_status || caps_result == NULL
            || caps_result->count != 1
            || g_hash_table_lookup(caps_result->table, "media-type") == NULL
            || g_hash_table_lookup(caps_result->media, "a4") == NULL)
        {
            puts("FAIL async capabilities");
            fail = 1;
        }
        else
            puts("PASS async capabilities");

        /* translation quality: de_DE falls back to the English translation */
        cpdbGetOptionTranslationWithQualityAsync(p, "PageSize", "de_DE",
                                                 quality_done_cb, NULL);
        run_loop();
        if (!quality_done || !quality_status || quality_result == NULL
            || strcmp(quality_result, "Translated-en") != 0
            || quality_result_value != CPDB_TR_FALLBACK_EN)
        {
            puts("FAIL async translation quality");
            fail = 1;
        }
        else
            puts("PASS async translation quality");

        /* print file: printFd is not implemented by the fake backend, so it
         * has to fall back to printSocket and stream the file data */
        sr = socket_reader_start();
        g_file_set_contents(print_path, print_content, -1, NULL);
        cpdbPrintFileAsync(p, print_path, file_print_done_cb, NULL);
        run_loop();
        received = socket_reader_stop(sr);

        if (!fileprint_done || !fileprint_status
            || fileprint_jobid == NULL || strcmp(fileprint_jobid, "job1") != 0)
        {
            puts("FAIL async print file");
            fail = 1;
        }
        else if (received == NULL || strcmp(received, print_content) != 0)
        {
            puts("FAIL async print file data mismatch");
            fail = 1;
        }
        else
            puts("PASS async print file");
        g_free(received);

        /* refresh: the backend still reports p1 */
        cpdbRefreshPrinterListAsync(f, "TEST", refresh_done_cb, NULL);
        run_loop();
        if (!refresh_done || !refresh_status || f->num_printers != 1)
        {
            printf("FAIL async refresh with p1 left %d printers\n",
                   f->num_printers);
            fail = 1;
        }
        else
            puts("PASS async refresh kept p1");

        /* refresh: the backend stops reporting p1 */
        refresh_done = refresh_status = FALSE;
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
    g_free(fake_socket_path);
    g_free(tr_result);
    g_free(sockprint_jobid);
    g_free(sockprint_socket);
    g_free(fileprint_jobid);
    if (caps_result)
        cpdbDeleteCapabilities(caps_result);
    g_free(quality_result);
    unlink(print_path);
    g_free(print_path);
    rmdir(temp_dir);
    g_free(temp_dir);

    return fail;
}
