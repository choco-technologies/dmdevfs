#define DMOD_ENABLE_REGISTRATION    ON
#define ENABLE_DIF_REGISTRATIONS    ON
#include "dmod_test.h"
#include "dmfsi.h"
#include "dmosi.h"
#include "dmhaman.h"
#include "libsystemd.h"
#include "dmdevfs_mockdrv.h"
#include "dmdrvi.h"
#include <string.h>
#include <errno.h>

/*
 * libsystemd node reporting.
 *
 * dmdevfs is mounted at /dev from fixtures/config with the test driver
 * dmdevfs_mockdrv (mockdrv/). libsystemd has the units from fixtures/units
 * and the rules from fixtures/rules loaded, so every report dmdevfs makes
 * starts a real process (dmdevfs_testsvc) as mon@<name> ("monitor"),
 * blk@<name> ("block"), dsp@<name> ("display"), inp@<name> ("input") or
 * aud@<name> ("audio"), and
 * every removal stops it again - both observable
 * through libsystemd_status(). A unit that was never reported does not exist
 * at all (-ENOENT).
 *
 * A unit is only ever stopped once its service is fully up (wait_ready()):
 * killing a process still starting up inside the loader can leave a global
 * loader lock held and hang every later module operation.
 */

#ifndef DMDEVFS_TEST_FIXTURES_DIR
#define DMDEVFS_TEST_FIXTURES_DIR "fixtures"
#endif

#define WAIT_MS     3000

typedef struct
{
    dmod_dmfsi_init_t       init;
    dmod_dmfsi_deinit_t     deinit;
    dmod_dmfsi_mounted_t    mounted;
    dmod_dmfsi_fopen_t      fopen;
    dmod_dmfsi_fclose_t     fclose;
    dmod_dmfsi_fread_t      fread;
    dmod_dmfsi_fwrite_t     fwrite;
    dmod_dmfsi_stat_t       stat;
    dmod_dmfsi_ioctl_t      ioctl;
} devfs_t;

static devfs_t          g_fs;
static bool             g_ready;
static dmfsi_context_t  g_mount;

static bool load_devfs(void)
{
    /* libsystemd is only the front: the units are kept by libsystemd_core, which the service manager loads on a
     * target (libsystemd >= 0.16). Without it libsystemd_scan answers -ENODEV. */
    if (Dmod_LoadModuleByName("libsystemd_core") == NULL || !Dmod_EnableModule("libsystemd_core", false, NULL))
    {
        return false;
    }
    if (Dmod_LoadModuleByName("dmdevfs") == NULL || !Dmod_EnableModule("dmdevfs", false, NULL))
    {
        return false;
    }
    Dmod_Context_t* module = Dmod_GetModuleContext("dmdevfs");
    g_fs.init    = Dmod_GetDifFunction(module, dmod_dmfsi_init_sig);
    g_fs.deinit  = Dmod_GetDifFunction(module, dmod_dmfsi_deinit_sig);
    g_fs.mounted = Dmod_GetDifFunction(module, dmod_dmfsi_mounted_sig);
    g_fs.fopen   = Dmod_GetDifFunction(module, dmod_dmfsi_fopen_sig);
    g_fs.fclose  = Dmod_GetDifFunction(module, dmod_dmfsi_fclose_sig);
    g_fs.fread   = Dmod_GetDifFunction(module, dmod_dmfsi_fread_sig);
    g_fs.fwrite  = Dmod_GetDifFunction(module, dmod_dmfsi_fwrite_sig);
    g_fs.stat    = Dmod_GetDifFunction(module, dmod_dmfsi_stat_sig);
    g_fs.ioctl   = Dmod_GetDifFunction(module, dmod_dmfsi_ioctl_sig);
    return g_fs.init && g_fs.deinit && g_fs.mounted && g_fs.fopen && g_fs.fclose && g_fs.fread && g_fs.fwrite &&
           g_fs.stat && g_fs.ioctl;
}

static bool wait_ready(const char* unit, const char* path);

void dmod_test_setup(void)
{
    if (!g_ready)
    {
        g_ready = load_devfs() &&
                  libsystemd_scan(DMDEVFS_TEST_FIXTURES_DIR "/units") == 0 &&
                  libsystemd_load_rules(DMDEVFS_TEST_FIXTURES_DIR "/rules") == 0;
    }
    g_mount = g_ready ? g_fs.init(DMDEVFS_TEST_FIXTURES_DIR "/config") : NULL;
    if (g_mount != NULL)
    {
        g_fs.mounted(g_mount, "/dev");
        /* Every mount starts mon@dmdevfs_mockdrv0, dsp@dmdevfs_mockdrv3,
         * inp@dmdevfs_mockdrv4 and aud@dmdevfs_mockdrv6 - let them come up
         * before any step (or the teardown) may stop them. */
        wait_ready("mon@dmdevfs_mockdrv0", "/dev/dmdevfs_mockdrv0");
        wait_ready("dsp@dmdevfs_mockdrv3", "/dev/dmdevfs_mockdrv3");
        wait_ready("inp@dmdevfs_mockdrv4", "/dev/dmdevfs_mockdrv4");
        wait_ready("aud@dmdevfs_mockdrv6", "/dev/dmdevfs_mockdrv6");
        wait_ready("rtc@dmdevfs_mockdrv8", "/dev/dmdevfs_mockdrv8");
        wait_ready("lora@dmdevfs_mockdrv10", "/dev/dmdevfs_mockdrv10");
    }
}

void dmod_test_teardown(void)
{
    if (g_mount != NULL)
    {
        g_fs.deinit(g_mount);
        g_mount = NULL;
    }
}

/** State of @p unit, or DMOSI_PROCESS_STATE_CREATED - 1 when it does not exist. */
static int unit_state(const char* unit)
{
    libsystemd_service_status_t status;
    return (libsystemd_status(unit, &status) == 0) ? (int)status.state : -1;
}

static bool wait_state(const char* unit, dmosi_process_state_t state)
{
    for (int waited = 0; waited < WAIT_MS; waited += 10)
    {
        if (unit_state(unit) == (int)state)
        {
            return true;
        }
        dmosi_thread_sleep(10);
    }
    return false;
}

/**
 * Wait until @p unit is running and its service is set up (it registers a
 * dmhaman handler named after its node path, see testsvc/testsvc.c).
 */
static bool wait_ready(const char* unit, const char* path)
{
    if (!wait_state(unit, DMOSI_PROCESS_STATE_RUNNING))
    {
        return false;
    }
    for (int waited = 0; waited < WAIT_MS; waited += 10)
    {
        if (dmhaman_get_handler(path) != NULL)
        {
            return true;
        }
        dmosi_thread_sleep(10);
    }
    return false;
}

/** Plug or unplug the block child of /dev/dmdevfs_mockdrv<major> through dmdevfs. */
static int set_plugged(const char* host, bool plugged)
{
    void* file = NULL;
    if (g_fs.fopen(g_mount, &file, host, DMFSI_O_RDWR, 0) != DMFSI_OK)
    {
        return -ENOENT;
    }
    int ret = g_fs.ioctl(g_mount, file, plugged ? DMDEVFS_MOCKDRV_IOCTL_PLUG : DMDEVFS_MOCKDRV_IOCTL_UNPLUG, NULL);
    g_fs.fclose(g_mount, file);
    return ret;
}

/** Driver statistics of /dev/dmdevfs_mockdrv<major>, fetched through dmdevfs (one host open). */
static int get_stats(const char* host, dmdevfs_mockdrv_stats_t* stats)
{
    void* file = NULL;
    if (g_fs.fopen(g_mount, &file, host, DMFSI_O_RDONLY, 0) != DMFSI_OK)
    {
        return -ENOENT;
    }
    int ret = g_fs.ioctl(g_mount, file, DMDEVFS_MOCKDRV_IOCTL_GET_STATS, stats);
    g_fs.fclose(g_mount, file);
    return ret;
}

DMOD_TEST_STEP(dmdevfs_reports_monitored_node_and_its_removal)
{
    DMOD_TEST_EXPECT_NOT_NULL(g_mount);
    DMOD_TEST_EXPECT_TRUE(wait_ready("mon@dmdevfs_mockdrv0", "/dev/dmdevfs_mockdrv0"));

    g_fs.deinit(g_mount);
    g_mount = NULL;
    DMOD_TEST_EXPECT_TRUE(wait_state("mon@dmdevfs_mockdrv0", DMOSI_PROCESS_STATE_TERMINATED));
}

DMOD_TEST_STEP(dmdevfs_skips_opted_out_and_unmonitored_nodes)
{
    DMOD_TEST_EXPECT_NOT_NULL(g_mount);
    DMOD_TEST_EXPECT_TRUE(wait_ready("mon@dmdevfs_mockdrv0", "/dev/dmdevfs_mockdrv0"));
    DMOD_TEST_EXPECT_EQ(unit_state("mon@dmdevfs_mockdrv1"), -1);    /* report=none */
    DMOD_TEST_EXPECT_EQ(unit_state("mon@dmdevfs_mockdrv2"), -1);    /* no GET_POLICY */
    DMOD_TEST_EXPECT_EQ(unit_state("blk@dmdevfs_mockdrv0"), -1);    /* host node is no block device */
}

DMOD_TEST_STEP(dmdevfs_reports_display_and_input_nodes)
{
    DMOD_TEST_EXPECT_NOT_NULL(g_mount);
    DMOD_TEST_EXPECT_TRUE(wait_ready("dsp@dmdevfs_mockdrv3", "/dev/dmdevfs_mockdrv3"));
    DMOD_TEST_EXPECT_TRUE(wait_ready("inp@dmdevfs_mockdrv4", "/dev/dmdevfs_mockdrv4"));
    DMOD_TEST_EXPECT_EQ(unit_state("inp@dmdevfs_mockdrv3"), -1);    /* display only */
    DMOD_TEST_EXPECT_EQ(unit_state("dsp@dmdevfs_mockdrv4"), -1);    /* input only */
    DMOD_TEST_EXPECT_EQ(unit_state("mon@dmdevfs_mockdrv3"), -1);
    DMOD_TEST_EXPECT_EQ(unit_state("dsp@dmdevfs_mockdrv5"), -1);    /* report=input */
    DMOD_TEST_EXPECT_EQ(unit_state("inp@dmdevfs_mockdrv5"), -1);    /* ... and no input device */
    DMOD_TEST_EXPECT_EQ(unit_state("dsp@dmdevfs_mockdrv2"), -1);    /* plain node */

    g_fs.deinit(g_mount);
    g_mount = NULL;
    DMOD_TEST_EXPECT_TRUE(wait_state("dsp@dmdevfs_mockdrv3", DMOSI_PROCESS_STATE_TERMINATED));
    DMOD_TEST_EXPECT_TRUE(wait_state("inp@dmdevfs_mockdrv4", DMOSI_PROCESS_STATE_TERMINATED));
}

DMOD_TEST_STEP(dmdevfs_reports_audio_nodes)
{
    DMOD_TEST_EXPECT_NOT_NULL(g_mount);
    DMOD_TEST_EXPECT_TRUE(wait_ready("aud@dmdevfs_mockdrv6", "/dev/dmdevfs_mockdrv6"));
    DMOD_TEST_EXPECT_EQ(unit_state("dsp@dmdevfs_mockdrv6"), -1);    /* audio only */
    DMOD_TEST_EXPECT_EQ(unit_state("mon@dmdevfs_mockdrv6"), -1);
    DMOD_TEST_EXPECT_EQ(unit_state("aud@dmdevfs_mockdrv7"), -1);    /* report=block */
    DMOD_TEST_EXPECT_EQ(unit_state("aud@dmdevfs_mockdrv3"), -1);    /* display, no audio */
    DMOD_TEST_EXPECT_EQ(unit_state("aud@dmdevfs_mockdrv2"), -1);    /* plain node */

    g_fs.deinit(g_mount);
    g_mount = NULL;
    DMOD_TEST_EXPECT_TRUE(wait_state("aud@dmdevfs_mockdrv6", DMOSI_PROCESS_STATE_TERMINATED));
}

DMOD_TEST_STEP(dmdevfs_reports_unset_rtc_and_stops_its_service)
{
    DMOD_TEST_EXPECT_NOT_NULL(g_mount);
    DMOD_TEST_EXPECT_TRUE(wait_ready("rtc@dmdevfs_mockdrv8", "/dev/dmdevfs_mockdrv8"));
    DMOD_TEST_EXPECT_EQ(unit_state("rtc@dmdevfs_mockdrv9"), -1); /* filtered by report=audio */
    DMOD_TEST_EXPECT_EQ(unit_state("rtc@dmdevfs_mockdrv2"), -1); /* not an RTC */
    g_fs.deinit(g_mount); g_mount = NULL;
    DMOD_TEST_EXPECT_TRUE(wait_state("rtc@dmdevfs_mockdrv8", DMOSI_PROCESS_STATE_TERMINATED));
}

DMOD_TEST_STEP(dmdevfs_reports_a_lora_radio_and_stops_its_service)
{
    DMOD_TEST_EXPECT_NOT_NULL(g_mount);
    DMOD_TEST_EXPECT_TRUE(wait_ready("lora@dmdevfs_mockdrv10", "/dev/dmdevfs_mockdrv10"));
    DMOD_TEST_EXPECT_EQ(unit_state("lora@dmdevfs_mockdrv11"), -1); /* filtered by report=audio */
    DMOD_TEST_EXPECT_EQ(unit_state("lora@dmdevfs_mockdrv2"), -1);  /* not a radio */
    g_fs.deinit(g_mount); g_mount = NULL;
    DMOD_TEST_EXPECT_TRUE(wait_state("lora@dmdevfs_mockdrv10", DMOSI_PROCESS_STATE_TERMINATED));
}

/** DMDRVI_IOCTL_DEVFS_GET_FRIEND on @p node through dmdevfs. */
static int get_friend(const char* node, dmdrvi_devfs_friend_t* f)
{
    void* file = NULL;
    if (g_fs.fopen(g_mount, &file, node, DMFSI_O_RDONLY, 0) != DMFSI_OK)
    {
        return -ENODEV;
    }
    int ret = g_fs.ioctl(g_mount, file, DMDRVI_IOCTL_DEVFS_GET_FRIEND, f);
    g_fs.fclose(g_mount, file);
    return ret;
}

static void ask_friend(dmdrvi_devfs_friend_t* f, uint32_t index, char* path, size_t path_size, char* role, size_t role_size)
{
    memset(f, 0, sizeof(*f));
    f->index = index;
    f->path = path;
    f->path_size = path_size;
    f->role = role;
    f->role_size = role_size;
}

DMOD_TEST_STEP(dmdevfs_has_no_device_secret_node_without_a_secret)
{
    void* fp = NULL;

    DMOD_TEST_EXPECT_NOT_NULL(g_mount);
    /* No secret in the mount's configuration string: no /dev/devkey */
    DMOD_TEST_EXPECT_NE(g_fs.fopen(g_mount, &fp, "/devkey", DMFSI_O_RDONLY, 0), 0);
    /* ... and the other built-in node is there as ever */
    DMOD_TEST_EXPECT_EQ(g_fs.fopen(g_mount, &fp, "/null", DMFSI_O_RDONLY, 0), 0);
    g_fs.fclose(g_mount, fp);
}

DMOD_TEST_STEP(dmdevfs_serves_the_device_secret_of_the_mount_string)
{
    void* fp = NULL;
    char buffer[80];
    size_t n = 0;
    dmfsi_stat_t st;

    /* "<config path>,<secret>": the secret is what follows the FIRST comma, commas included */
    g_fs.deinit(g_mount);
    g_mount = g_fs.init(DMDEVFS_TEST_FIXTURES_DIR "/config,hunter2, with a comma#@!");
    DMOD_TEST_EXPECT_NOT_NULL(g_mount);

    DMOD_TEST_EXPECT_EQ(g_fs.fopen(g_mount, &fp, "/devkey", DMFSI_O_RDONLY, 0), 0);
    memset(buffer, 0x55, sizeof(buffer));
    DMOD_TEST_EXPECT_EQ(g_fs.fread(g_mount, fp, buffer, sizeof(buffer), &n), 0);
    DMOD_TEST_EXPECT_EQ(n, strlen("hunter2, with a comma#@!"));
    DMOD_TEST_EXPECT_EQ(memcmp(buffer, "hunter2, with a comma#@!", n), 0);
    DMOD_TEST_EXPECT_EQ(g_fs.fread(g_mount, fp, buffer, sizeof(buffer), &n), 0);     /* the end of it */
    DMOD_TEST_EXPECT_EQ(n, 0);
    DMOD_TEST_EXPECT_NE(g_fs.fwrite(g_mount, fp, "x", 1, &n), 0);                     /* read-only */
    g_fs.fclose(g_mount, fp);

    DMOD_TEST_EXPECT_EQ(g_fs.stat(g_mount, "/devkey", &st), 0);
    DMOD_TEST_EXPECT_EQ(st.size, strlen("hunter2, with a comma#@!"));

    /* the configuration still came from the path before the comma: the mock drivers are there */
    DMOD_TEST_EXPECT_EQ(g_fs.fopen(g_mount, &fp, "/dmdevfs_mockdrv1", DMFSI_O_RDONLY, 0), 0);
    g_fs.fclose(g_mount, fp);

    g_fs.deinit(g_mount);
    g_mount = NULL;

    /* a secret that is too long, and one with no path, are not taken as they are */
    DMOD_TEST_EXPECT_NULL(g_fs.init(",only-a-secret"));
}

DMOD_TEST_STEP(dmdevfs_finds_friends_of_a_node)
{
    dmdrvi_devfs_friend_t f;
    char path[64], role[16];

    DMOD_TEST_EXPECT_NOT_NULL(g_mount);

    /* NULL buffers: the lengths only */
    ask_friend(&f, 0, NULL, 0, NULL, 0);
    DMOD_TEST_EXPECT_EQ(get_friend("/dmdevfs_mockdrv3", &f), -ERANGE);
    DMOD_TEST_EXPECT_EQ(f.path_length, strlen("/dev/dmdevfs_mockdrv4"));
    DMOD_TEST_EXPECT_EQ(f.role_length, strlen("touch"));

    /* Exactly large enough */
    ask_friend(&f, 0, path, strlen("/dev/dmdevfs_mockdrv4") + 1, role, strlen("touch") + 1);
    DMOD_TEST_EXPECT_EQ(get_friend("/dmdevfs_mockdrv3", &f), 0);
    DMOD_TEST_EXPECT_EQ(strcmp(path, "/dev/dmdevfs_mockdrv4"), 0);
    DMOD_TEST_EXPECT_EQ(strcmp(role, "touch"), 0);

    /* One byte short */
    ask_friend(&f, 0, path, strlen("/dev/dmdevfs_mockdrv4"), role, sizeof(role));
    DMOD_TEST_EXPECT_EQ(get_friend("/dmdevfs_mockdrv3", &f), -ERANGE);

    ask_friend(&f, 1, path, sizeof(path), role, sizeof(role));
    DMOD_TEST_EXPECT_EQ(get_friend("/dmdevfs_mockdrv3", &f), -ENOENT);

    ask_friend(&f, 0, path, sizeof(path), role, sizeof(role));
    DMOD_TEST_EXPECT_EQ(get_friend("/dmdevfs_mockdrv4", &f), 0);
    DMOD_TEST_EXPECT_EQ(strcmp(path, "/dev/dmdevfs_mockdrv3"), 0);
    DMOD_TEST_EXPECT_EQ(strcmp(role, ""), 0);

    ask_friend(&f, 0, path, sizeof(path), role, sizeof(role));
    DMOD_TEST_EXPECT_EQ(get_friend("/dmdevfs_mockdrv0", &f), -ENOENT);   /* no group */
}

/** DMDRVI_IOCTL_DEVFS_GET_GROUP on @p node through dmdevfs. */
static int get_group_name(const char* node, dmdrvi_devfs_group_t* g)
{
    void* file = NULL;
    if (g_fs.fopen(g_mount, &file, node, DMFSI_O_RDONLY, 0) != DMFSI_OK)
    {
        return -ENODEV;
    }
    int ret = g_fs.ioctl(g_mount, file, DMDRVI_IOCTL_DEVFS_GET_GROUP, g);
    g_fs.fclose(g_mount, file);
    return ret;
}

DMOD_TEST_STEP(dmdevfs_tells_the_group_of_a_node)
{
    dmdrvi_devfs_group_t g;

    DMOD_TEST_EXPECT_NOT_NULL(g_mount);

    memset(&g, 'x', sizeof(g));
    DMOD_TEST_EXPECT_EQ(get_group_name("/dmdevfs_mockdrv3", &g), 0);
    DMOD_TEST_EXPECT_EQ(strcmp(g.name, "panel"), 0);
    memset(&g, 'x', sizeof(g));
    DMOD_TEST_EXPECT_EQ(get_group_name("/dmdevfs_mockdrv4", &g), 0);
    DMOD_TEST_EXPECT_EQ(strcmp(g.name, "panel"), 0);                  /* the members of a group have its name */
    memset(&g, 'x', sizeof(g));
    DMOD_TEST_EXPECT_EQ(get_group_name("/dmdevfs_mockdrv0", &g), 0);
    DMOD_TEST_EXPECT_EQ(strcmp(g.name, ""), 0);                       /* no group: an empty name */
}

DMOD_TEST_STEP(dmdevfs_reports_hot_plugged_block_node_and_its_removal)
{
    DMOD_TEST_EXPECT_NOT_NULL(g_mount);
    DMOD_TEST_EXPECT_EQ(set_plugged("/dmdevfs_mockdrv0", true), 0);
    DMOD_TEST_EXPECT_TRUE(wait_ready("blk@dmdevfs_mockdrv0_0", "/dev/dmdevfs_mockdrv0/0"));
    DMOD_TEST_EXPECT_EQ(unit_state("mon@dmdevfs_mockdrv0_0"), -1);  /* child has no GET_POLICY */

    DMOD_TEST_EXPECT_EQ(set_plugged("/dmdevfs_mockdrv0", false), 0);
    DMOD_TEST_EXPECT_TRUE(wait_state("blk@dmdevfs_mockdrv0_0", DMOSI_PROCESS_STATE_TERMINATED));
}

DMOD_TEST_STEP(dmdevfs_hot_plugged_node_inherits_report_setting)
{
    DMOD_TEST_EXPECT_NOT_NULL(g_mount);
    DMOD_TEST_EXPECT_EQ(set_plugged("/dmdevfs_mockdrv1", true), 0);  /* report=none */
    DMOD_TEST_EXPECT_EQ(set_plugged("/dmdevfs_mockdrv2", true), 0);  /* default: all */
    DMOD_TEST_EXPECT_TRUE(wait_ready("blk@dmdevfs_mockdrv2_0", "/dev/dmdevfs_mockdrv2/0"));
    DMOD_TEST_EXPECT_EQ(unit_state("blk@dmdevfs_mockdrv1_0"), -1);
}

DMOD_TEST_STEP(dmdevfs_opens_only_block_nodes_to_scan_partitions)
{
    DMOD_TEST_EXPECT_NOT_NULL(g_mount);
    DMOD_TEST_EXPECT_EQ(set_plugged("/dmdevfs_mockdrv1", true), 0);  /* report=none */
    DMOD_TEST_EXPECT_EQ(set_plugged("/dmdevfs_mockdrv2", true), 0);  /* default: all */
    /* One hot-plug thread, in order: mock1's child has been handled once
     * mock2's is reported. */
    DMOD_TEST_EXPECT_TRUE(wait_ready("blk@dmdevfs_mockdrv2_0", "/dev/dmdevfs_mockdrv2/0"));

    dmdevfs_mockdrv_stats_t stats;
    /* Plain host node: probed once at mount, never opened again for its
     * partition table since it is no block device - plus get_stats() and
     * set_plugged() themselves. */
    DMOD_TEST_EXPECT_EQ(get_stats("/dmdevfs_mockdrv2", &stats), 0);
    DMOD_TEST_EXPECT_EQ(stats.host_opens, 3u);
    /* report=none: neither the host nor its block child are opened by dmdevfs. */
    DMOD_TEST_EXPECT_EQ(get_stats("/dmdevfs_mockdrv1", &stats), 0);
    DMOD_TEST_EXPECT_EQ(stats.host_opens, 2u);
    DMOD_TEST_EXPECT_EQ(stats.child_opens, 0u);
}

DMOD_TEST_STEP(dmdevfs_reports_removal_of_plugged_node_on_teardown)
{
    DMOD_TEST_EXPECT_NOT_NULL(g_mount);
    DMOD_TEST_EXPECT_EQ(set_plugged("/dmdevfs_mockdrv2", true), 0);
    DMOD_TEST_EXPECT_TRUE(wait_ready("blk@dmdevfs_mockdrv2_0", "/dev/dmdevfs_mockdrv2/0"));

    g_fs.deinit(g_mount);   /* no unplug: teardown alone must report it */
    g_mount = NULL;
    DMOD_TEST_EXPECT_TRUE(wait_state("blk@dmdevfs_mockdrv2_0", DMOSI_PROCESS_STATE_TERMINATED));
    DMOD_TEST_EXPECT_TRUE(wait_state("mon@dmdevfs_mockdrv0", DMOSI_PROCESS_STATE_TERMINATED));
}

DMOD_TEST_STEP(device_access_modes_are_translated_at_the_filesystem_boundary)
{
    DMOD_TEST_EXPECT_NOT_NULL(g_mount);
    if (g_mount == NULL) return;
    const int modes[] = {DMFSI_O_RDONLY, DMFSI_O_WRONLY, DMFSI_O_RDWR,
        DMFSI_O_WRONLY | DMFSI_O_CREAT | DMFSI_O_TRUNC, DMFSI_O_RDWR | DMFSI_O_APPEND};
    const int expected[] = {DMDRVI_O_RDONLY, DMDRVI_O_WRONLY, DMDRVI_O_RDWR,
        DMDRVI_O_WRONLY | DMFSI_O_CREAT | DMFSI_O_TRUNC, DMDRVI_O_RDWR | DMFSI_O_APPEND};
    for (size_t i = 0; i < sizeof(modes)/sizeof(modes[0]); ++i) {
        void* file = NULL; uint32_t flags = 0;
        DMOD_TEST_EXPECT_EQ(g_fs.fopen(g_mount, &file, "/dmdevfs_mockdrv2", modes[i], 0), DMFSI_OK);
        DMOD_TEST_EXPECT_NOT_NULL(file);
        if (file != NULL) {
            DMOD_TEST_EXPECT_EQ(g_fs.ioctl(g_mount, file, DMDEVFS_MOCKDRV_IOCTL_GET_OPEN_FLAGS, &flags), 0);
            DMOD_TEST_EXPECT_EQ(flags, (uint32_t)expected[i]);
            DMOD_TEST_EXPECT_EQ(g_fs.fclose(g_mount, file), DMFSI_OK);
        }
    }
    void* invalid = (void*)1;
    DMOD_TEST_EXPECT_EQ(g_fs.fopen(g_mount, &invalid, "/dmdevfs_mockdrv2", 0, 0), DMFSI_ERR_INVALID);
    DMOD_TEST_EXPECT_NULL(invalid);
}
