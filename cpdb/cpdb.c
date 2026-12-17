#include "cpdb.h"

/**
 * If CPDB has been initialized
 */
volatile gboolean initialized = FALSE;

/**
 * Table matching common IPP options prefix to groups
 */
const char *cpdbGroupTable[][2] = {

    {CPDB_OPTION_COPIES,                        CPDB_GROUP_COPIES},
    {CPDB_OPTION_COLLATE,                       CPDB_GROUP_COPIES}, 
    {CPDB_OPTION_COPIES_SUPPORTED,              CPDB_GROUP_COPIES},

    {CPDB_OPTION_MEDIA,                         CPDB_GROUP_MEDIA},
    {CPDB_OPTION_MEDIA_TYPE,                    CPDB_GROUP_MEDIA},

    {CPDB_OPTION_SIDES,                         CPDB_GROUP_PAGE_MGMT},
    {CPDB_OPTION_MIRROR,                        CPDB_GROUP_PAGE_MGMT},
    {CPDB_OPTION_BOOKLET,                       CPDB_GROUP_PAGE_MGMT},
    {CPDB_OPTION_PAGE_SET,                      CPDB_GROUP_PAGE_MGMT},
    {CPDB_OPTION_NUMBER_UP,                     CPDB_GROUP_PAGE_MGMT},
    {CPDB_OPTION_PAGE_BORDER,                   CPDB_GROUP_PAGE_MGMT},
    {CPDB_OPTION_PAGE_RANGES,                   CPDB_GROUP_PAGE_MGMT},
    {CPDB_OPTION_ORIENTATION,                   CPDB_GROUP_PAGE_MGMT},

    {CPDB_OPTION_POSITION,                      CPDB_GROUP_SCALING},
    {CPDB_OPTION_PRINT_SCALING,                 CPDB_GROUP_SCALING},
    {CPDB_OPTION_FIDELITY,                      CPDB_GROUP_SCALING},

    {CPDB_OPTION_COLOR_MODE,                    CPDB_GROUP_COLOR},

    {CPDB_OPTION_PRINT_QUALITY,                 CPDB_GROUP_QUALITY},
    {CPDB_OPTION_RESOLUTION,                    CPDB_GROUP_QUALITY},
    
    {CPDB_OPTION_FINISHINGS,                    CPDB_GROUP_FINISHINGS},
    {CPDB_OPTION_OUTPUT_BIN,                    CPDB_GROUP_FINISHINGS},
    {CPDB_OPTION_PAGE_DELIVERY,                 CPDB_GROUP_FINISHINGS},

    {CPDB_OPTION_JOB_NAME,                      CPDB_GROUP_JOB_MGMT},
    {CPDB_OPTION_JOB_SHEETS,                    CPDB_GROUP_JOB_MGMT},
    {CPDB_OPTION_JOB_PRIORITY,                  CPDB_GROUP_JOB_MGMT},
    {CPDB_OPTION_BILLING_INFO,                  CPDB_GROUP_JOB_MGMT},
    {CPDB_OPTION_JOB_HOLD_UNTIL,                CPDB_GROUP_JOB_MGMT}
    
};

static void cpdbDebugLog(CpdbDebugLevel msg_lvl, const char *msg);

const char *cpdbGetVersion()
{
    return PACKAGE_VERSION;
}

void cpdbInit()
{
    if (!initialized)
    {
        bindtextdomain(CPDB_GETTEXT_PACKAGE, CPDB_LOCALEDIR);
        initialized = TRUE;
    }
}

char **cpdbNewCStringArray(int num_elems)
{
    return malloc(sizeof(char *) * num_elems);
}

gboolean cpdbGetBoolean(const char *g)
{
    if (!g)
        return FALSE;

    if (g_str_equal(g, "true"))
        return TRUE;

    return FALSE;
}

char *cpdbConcatSep(const char *s1, const char *s2)
{
    size_t len;
    char *s;

    if (s1 == NULL || s2 == NULL)
        return NULL;

    len = strlen(s1) + strlen(s2) + 2;
    s = malloc(len);
    if (s == NULL)
        return NULL;
    snprintf(s, len, "%s#%s", s1, s2);
    return s;
}

char *cpdbConcatPath(const char *s1, const char *s2)
{
    size_t len;
    char *s;

    if (s1 == NULL || s2 == NULL)
        return NULL;

    /* An empty s1 has no trailing character to inspect and no directory
     * to prepend, so the result is just s2. */
    if (*s1 == '\0')
        return strdup(s2);

    len = strlen(s1) + strlen(s2) + 2;
    s = malloc(len);
    if (s == NULL)
        return NULL;
    if (s1[strlen(s1) - 1] == '/')
        snprintf(s, len, "%s%s", s1, s2);
    else
        snprintf(s, len, "%s/%s", s1, s2);
    return s;
}

void cpdbUnpackStringArray(GVariant *variant, int num_val, char ***val)
{
    GVariantIter *iter;

    if (!num_val)
    {
        *val = NULL;
        return;
    }
    char **array = (char **)malloc(sizeof(char *) * num_val);
    if (array == NULL)
    {
        *val = NULL;
        return;
    }

    g_variant_get(variant, "a(s)", &iter);

    int i = 0;
    char *str;
    for (i = 0; i < num_val; i++)
    {
        g_variant_iter_loop(iter, "(s)", &str);
        array[i] = g_strdup(str);
    }
    g_variant_iter_free(iter);
    *val = array;
}

GVariant *cpdbPackStringArray(int num_val, char **val)
{
    GVariantBuilder *builder;
    GVariant *values;
    builder = g_variant_builder_new(G_VARIANT_TYPE("a(s)"));
    for (int i = 0; i < num_val; i++)
    {
        g_variant_builder_add(builder, "(s)", val[i]);
    }

    if (num_val == 0)
        g_variant_builder_add(builder, "(s)", "NA");

    values = g_variant_builder_end(builder);
    g_variant_builder_unref(builder);
    return values;
}

GVariant *cpdbPackMediaArray(int num_val, int (*margins)[4])
{
	GVariantBuilder *builder;
	GVariant *values;
	builder = g_variant_builder_new(G_VARIANT_TYPE("a(iiii)"));
	for (int i = 0; i < num_val; i++)
	{
		g_variant_builder_add(builder, "(iiii)", 
							  margins[i][0], margins[i][1], margins[i][2], margins[i][3]);
	}
	
	values = g_variant_builder_end(builder);
	g_variant_builder_unref(builder);
	return values;
}

char *cpdbGetAbsolutePath(const char *file_path)
{
    if (!file_path)
        return NULL;

    if (file_path[0] == '/')
        return g_strdup(file_path);

    if (file_path[0] == '~')
    {
        struct passwd *passwdEnt = getpwuid(getuid());
        char *home;

        if (passwdEnt == NULL || passwdEnt->pw_dir == NULL)
            return NULL;
        home = passwdEnt->pw_dir;
        if (file_path[1] != '/' && file_path[1] != '\0')
            return NULL;

        size_t len = strlen(home) + strlen(file_path);
        char *fp = malloc(len);
        if (fp == NULL)
            return NULL;
        snprintf(fp, len, "%s%s", home, file_path + 1);
        return fp;
    }

    char *cwd = getcwd(NULL, 0);
    if (cwd == NULL)
        return NULL;
    size_t len = strlen(cwd) + strlen(file_path) + 2;
    char *fp = malloc(len);
    if (fp == NULL)
    {
        free(cwd);
        return NULL;
    }
    snprintf(fp, len, "%s/%s", cwd, file_path);
    free(cwd);
    return fp;
}

char *cpdbGetUserConfDir()
{
    char *config_dir;

    /* Use GLib's XDG handling instead of reading the environment directly:
     * it applies the XDG rules ($XDG_CONFIG_HOME, falling back to
     * $HOME/.config) and ignores relative paths, which would otherwise let
     * the config location point anywhere. */
    config_dir = cpdbConcatPath(g_get_user_config_dir(), "cpdb");
    if (config_dir == NULL)
        return NULL;

    if (access(config_dir, R_OK) == 0 || mkdir(config_dir, CPDB_USRCONFDIR_PERM) == 0)
        return config_dir;

    g_free(config_dir);
    return NULL;
}

char *cpdbGetSysConfDir()
{
    char *config_dir = NULL;
    const char * const *dirs;

#ifdef CPDB_SYSCONFDIR
    config_dir = cpdbConcatPath(CPDB_SYSCONFDIR, "cpdb");
    if (access(config_dir, R_OK) == 0 || mkdir(config_dir, CPDB_SYSCONFDIR_PERM) == 0)
        return config_dir;
    g_free(config_dir);
#endif

    /* Same XDG handling as above for $XDG_CONFIG_DIRS (default /etc/xdg). */
    for (dirs = g_get_system_config_dirs(); *dirs != NULL; dirs++)
    {
        config_dir = cpdbConcatPath(*dirs, "cpdb");
        if (access(config_dir, R_OK) == 0 || mkdir(config_dir, CPDB_SYSCONFDIR_PERM) == 0)
            return config_dir;
        g_free(config_dir);
    }

    const char* static_path = "/etc/cpdb";
    if (access(static_path, R_OK) == 0 || mkdir(static_path, CPDB_SYSCONFDIR_PERM) == 0)
    {
        config_dir = g_strdup(static_path);
        return config_dir;
    }

    return NULL;
}

char *cpdbGetGroup(const char *option_name)
{
    if (option_name == NULL)
    {
        cpdbDebugLog(CPDB_DEBUG_LEVEL_WARN, "Invalid params: cpdbGetCommonGroup()\n");
        return NULL;
    }

    int num_group = sizeof(cpdbGroupTable) / sizeof(cpdbGroupTable[0]);
    for (int i = 0; i < num_group; i++)
    {
        if (strncmp(option_name, cpdbGroupTable[i][0], strlen(cpdbGroupTable[i][0])) == 0)
            return g_strdup(cpdbGroupTable[i][1]);
    }

    return g_strdup(CPDB_GROUP_ADVANCED);
}

char *cpdbGetGroupTranslation2(const char *group_name, const char *lang)
{
    setenv("LANGUAGE", lang, 1);

    {
        extern int  _nl_msg_cat_cntr;
        ++_nl_msg_cat_cntr;
    }

    return g_strdup(_(group_name));
}

static void cpdbDebugLog(CpdbDebugLevel msg_lvl, const char *msg)
{
    FILE *log_file = NULL, *out;
    char *env_cdl, *env_cdlf;
    CpdbDebugLevel dbg_lvl;

    if (msg == NULL)
        return;

    dbg_lvl = CPDB_DEBUG_LEVEL_ERROR;
    if (env_cdl = getenv(CPDB_DEBUG_LEVEL))
    {
		if (strncasecmp(env_cdl, "debug", 5) == 0)
			dbg_lvl = CPDB_DEBUG_LEVEL_DEBUG;
        else if (strncasecmp(env_cdl, "info", 4) == 0)
            dbg_lvl = CPDB_DEBUG_LEVEL_INFO;
        else if (strncasecmp(env_cdl, "warn", 4) == 0)
            dbg_lvl = CPDB_DEBUG_LEVEL_WARN;
    }
    if (msg_lvl < dbg_lvl)
		return;
    
    out = stderr;
    if (env_cdlf = getenv(CPDB_DEBUG_LOGFILE))
    {
        if ((log_file = fopen(env_cdlf, "a")) != NULL)
			out = log_file;
	}

	switch(msg_lvl)
	{
		case CPDB_DEBUG_LEVEL_DEBUG:
			fprintf(out, "[Debug] %s", msg);
			break;
		case CPDB_DEBUG_LEVEL_INFO:
			fprintf(out, "[Info] %s", msg);
			break;
		case CPDB_DEBUG_LEVEL_WARN:
			fprintf(out, "[Warn] %s", msg);
			break;
		case CPDB_DEBUG_LEVEL_ERROR:
			fprintf(out, "[Error] %s", msg);
			break;
	}
}

void cpdbFDebugPrintf(CpdbDebugLevel msg_lvl, const char *fmt, ...)
{
    va_list argptr;
	char buf[CPDB_BSIZE], msg[CPDB_BSIZE + 12];
	
	va_start(argptr, fmt);
	vsnprintf(buf, sizeof(buf), fmt, argptr);
    snprintf(msg, sizeof(msg), "[Frontend] %s", buf);
	va_end(argptr);
	
	cpdbDebugLog(msg_lvl, msg);
}

void cpdbBDebugPrintf(CpdbDebugLevel msg_lvl, const char *backend_name,
                        const char *fmt, ...)
{
    va_list argptr;
	char buf[CPDB_BSIZE], msg[CPDB_BSIZE + 12];
	
	va_start(argptr, fmt);
	vsnprintf(buf, sizeof(buf), fmt, argptr);
    snprintf(msg, sizeof(msg), "[Backend %s] %s", backend_name, buf);
	va_end(argptr);
	
	cpdbDebugLog(msg_lvl, msg);
}
