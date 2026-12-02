/**
 * @file dmdevfs.c
 * @brief DMOD Driver File System - Implementation
 * @author Patryk Kubiak
 * 
 * This is a driver-based file system that provides an interface to access
 * files through hardware drivers or external storage.
 */

#define DMOD_ENABLE_REGISTRATION    ON
#define ENABLE_DIF_REGISTRATIONS    ON
#include "dmod.h"
#include "dmdevfs.h"
#include "dmfsi.h"
#include "dmlist.h"
#include "dmini.h"
#include "dmdrvi.h"
#include "dmosi.h"
#include "libsystemd.h"
#include "dmpart.h"
#include <errno.h>
#include <string.h>

/**
 * @brief Magic number for DMDEVFS context validation
 */
#define DMDEVFS_CONTEXT_MAGIC 0x444D4456  // 'DMDV'
#define ROOT_DIRECTORY_NAME "/"
#define MAX_PATH_LENGTH     (DMOD_MAX_MODULE_NAME_LENGTH + 20)

/**
 * @brief Longest path of a configuration file - "/mnt/<label>/cfg/drivers/<module>/<file>.ini"
 *        does not fit in MAX_PATH_LENGTH, which is the length of a node path
 */
#define CONFIG_PATH_LENGTH  128

/**
 * @brief Configuration directory of a mount point: "<mount point>/cfg/drivers"
 *        (see DMDEVFS_IOCTL_ADD_CONFIG_DIR)
 */
#define DMDEVFS_CONFIG_DIR      "cfg/drivers"
#define INI_MAIN_SECTION "main"

/**
 * @brief Name (and resulting root-level path) of the built-in null device
 *
 * Exposed unconditionally on every dmdevfs mount, without any configuration
 * file - reads report EOF immediately and writes silently discard their data,
 * matching the usual meaning of /dev/null. Implemented directly by dmdevfs
 * (see driver_node_t::is_builtin) rather than by a loaded dmdrvi driver
 * module, since a device this trivial does not warrant one.
 */
#define DMDEVFS_NULL_DEVICE_NAME "null"

/**
 * @brief Name of the built-in device secret node, and the longest secret it holds
 *
 * dmdevfs takes the device secret the platform gives in the mount's configuration
 * string ("<config path>,<secret>", see dmod-boot) and serves it as a read-only file
 * at the root of that mount. It is the root of whatever the system keeps encrypted at rest (see
 * dmsecrets): a module reads it to derive its own key and never keeps it. It is a
 * node like any other, so when the system has users, permissions on it say who may
 * read it. A system whose platform has no secret simply has no such node.
 */
#define DMDEVFS_DEVKEY_DEVICE_NAME "devkey"
#define DMDEVFS_DEVKEY_MAX_SIZE    64

/*
 * Device classes dmdevfs reports nodes under to libsystemd: DMDEVFS_CLASS_*
 * in dmdevfs.h (see report_node_added()).
 */

/**
 * @brief Bits of driver_node_t::report_mask / driver_node_t::reported
 */
#define DMDEVFS_REPORT_MONITOR  0x01u
#define DMDEVFS_REPORT_BLOCK    0x02u
#define DMDEVFS_REPORT_DISPLAY  0x04u
#define DMDEVFS_REPORT_INPUT    0x08u
#define DMDEVFS_REPORT_AUDIO    0x10u
#define DMDEVFS_REPORT_RTC      0x20u
#define DMDEVFS_REPORT_LORA     0x40u
#define DMDEVFS_REPORT_ALL      (DMDEVFS_REPORT_MONITOR | DMDEVFS_REPORT_BLOCK | \
                                 DMDEVFS_REPORT_DISPLAY | DMDEVFS_REPORT_INPUT | \
                                 DMDEVFS_REPORT_AUDIO | DMDEVFS_REPORT_RTC | \
                                 DMDEVFS_REPORT_LORA)

/**
 * @brief Configuration key limiting what a device's nodes are reported as
 *
 * "all" (default), "monitor", "block", "display", "input", "audio" or "none" - e.g.
 * "none" for raw flash that must never be picked up by automount. Read from
 * the same place as friends_group (see configure_driver()); hot-plugged nodes
 * inherit it.
 */
#define DMDEVFS_REPORT_KEY      "report"

/**
 * @brief Hot-plug worker thread configuration
 *
 * MAL notifications (dmdrvi_device_available()/_unavailable()) only enqueue an
 * event and return - the actual work (searching/mutating the driver list) is
 * done on this dedicated thread, so a driver announcing a hot-plug event never
 * blocks on dmdevfs-internal bookkeeping.
 *
 * Pending events are kept in a dmlist_context_t (g_hotplug_events) rather than
 * a fixed-length queue, so a burst of hot-plug notifications can no longer
 * overflow a hard capacity and get silently dropped - it only fails if the
 * per-event allocation itself fails.
 *
 * The stack has to cover more than dmdevfs's own bookkeeping: this thread is
 * what invokes each driver's dmdrvi_path_ready(), and that callback is by
 * design a place where a driver reports the node onwards to whoever is
 * listening. dmtty does exactly that - it hands the node to libsystemd, which
 * (once device rules are loaded) matches it against a rule and starts the
 * matching unit right there on this thread, parsing the unit file through
 * dmini and loading the service's module on the way. Measured peak for that
 * chain - dmdrvi_path_ready -> libsystemd_notify_device_added -> rule match ->
 * console@<tty> -> Dmod_RunModuleDetached - is 2128 bytes, so the previous
 * 512 was roughly a quarter of what the path actually needs and overflowed as
 * soon as a device was reported after the rules had been loaded (i.e. on any
 * genuine runtime hot-plug, not just at boot). 4096 leaves a ~2x margin over
 * the measurement.
 *
 * dmdevfs now reports nodes to libsystemd itself on this thread as well
 * (report_node_added()/report_node_removed()): the same notify -> rule ->
 * start chain, preceded by a short open/ioctl/close probe of the node. A
 * removal also waits (up to the unit's stop_timeout_ms) for services that
 * stop gracefully, so hot-plug events queue up behind it meanwhile.
 */
#define DMDEVFS_HOTPLUG_THREAD_PRIORITY     1
#define DMDEVFS_HOTPLUG_THREAD_STACK_SIZE   (4096 + DMOSI_THREAD_STACK_OVERHEAD)
#define DMDEVFS_HOTPLUG_THREAD_NAME         "dmdevfs_hotplug"

/**
 * @brief Type definition for path strings
 */
typedef char path_t[MAX_PATH_LENGTH];

typedef struct driver_node
{
    dmdrvi_context_t driver_context;    // Driver-specific context
    Dmod_Context_t*  driver;            // Driver module context
    dmdrvi_dev_num_t dev_num;           // Device number assigned to the driver
    bool was_loaded;                    // Indicates if the driver was loaded by dmdevfs
    bool was_enabled;                   // Indicates if the driver was enabled by dmdevfs
    bool is_dynamic;                    // True for devices announced via dmdrvi_device_available() (hot-plug);
                                         // such nodes share driver_context/driver with their owning node and must
                                         // never be passed to dmdrvi_free()/cleanup_driver_module() themselves.
    bool is_builtin;                    // True for devices implemented directly by dmdevfs (e.g. the "null"
                                         // device) rather than backed by a loaded dmdrvi driver module; driver
                                         // and driver_context are unused (NULL) for these nodes.
    bool is_devkey;                     // True (together with is_builtin) for the device secret node: read-only,
                                         // serves secret[0..secret_size).
    uint8_t secret[DMDEVFS_DEVKEY_MAX_SIZE]; // The device secret (is_devkey only)
    size_t secret_size;
    bool is_partition;                  // True for a partition of a block node (see scan_partitions()): shares
                                         // driver, driver_context and dev_num with that node, I/O is shifted by
                                         // part_offset and clipped to part_length. Never passed to dmdrvi_free().
    dmdrvi_offset_t part_offset;        // Partition start on the parent device, in bytes (is_partition only)
    dmdrvi_size_t part_length;          // Partition size in bytes (is_partition only)
    char* parent_path;                  // Owned copy of the parent node's path - its dmdrvi_stat() path (is_partition only)
    char* friends_group;                // Optional friends_group copied from the owning configuration.
    char* friend_role;                  // Optional friend_role copied from the owning configuration.
    path_t path;                        // Path associated with the driver
    uint8_t report_mask;                // DMDEVFS_REPORT_* classes this node may be reported under (report= key).
    uint8_t reported;                   // DMDEVFS_REPORT_* classes this node is currently reported under to
                                         // libsystemd; guarded by g_devfs_mutex (see report_node_added()).
    int  open_count;                    // Number of file_handle_t's currently open against this node (see
                                         // _fopen()/_fclose()) - guards the free below against a still-open handle.
    bool removed;                       // True once process_device_unavailable() has taken this node out of
                                         // mount->drivers - the node itself is only actually freed once
                                         // open_count also reaches zero (see _fclose()), so a handle opened
                                         // before removal can keep reading/writing/closing it safely instead of
                                         // dereferencing memory dmdevfs already freed out from under it.
    char* config_dir;                   // Owned copy of the mount point whose configuration directory configured this
                                         // driver (see DMDEVFS_IOCTL_ADD_CONFIG_DIR); NULL for the mount's own configuration.
    bool free_context_on_release;       // Set when its configuration directory is unloaded: dmdrvi_free() and release
                                         // the module once the last reference is gone (see release_driver_node_ref()),
                                         // not while a handle - on it or on a node sharing its context - is still open.
    struct driver_node* context_owner;  // A partition or hot-plugged node removed with its owner's configuration
                                         // directory: the owner, which it holds a reference on until it is freed.
} driver_node_t;

typedef struct
{
    driver_node_t* driver;   // Last driver
    char* directory_path;   // Directory path
} directory_node_t;

/**
 * @brief Lookup key used to find a dynamic (hot-plugged) driver_node_t by
 *        the (driver context, device number) pair reported through the
 *        dmdrvi hot-plug MAL callbacks.
 */
typedef struct
{
    dmdrvi_context_t context;
    const dmdrvi_dev_num_t* dev_num;
} dynamic_device_lookup_t;

/**
 * @brief Hot-plug event queued from dmdrvi_device_available()/_unavailable()
 *        for the hot-plug worker thread to process.
 *
 * context == NULL is reserved as the shutdown sentinel (see dmod_deinit()).
 */
typedef struct
{
    dmdrvi_context_t context;
    dmdrvi_dev_num_t dev_num;
    bool available;   // true: device became available, false: no longer available
    uint64_t mount_generation; // Reject queued notifications for a reused mount address.
    dmfsi_context_t mounted;    // Not NULL: report the nodes of this mount instead (see dmfsi_dmdevfs_mounted())
    char* config_dir;           // Not NULL (owned): load (config_add) or unload the configuration directory of this
                                 // mount point instead, in the mount `mounted` (see DMDEVFS_IOCTL_ADD_CONFIG_DIR)
    bool config_add;
} hotplug_event_t;

/**
 * @brief One discovered config file, shared by the pending_driver_t entries
 *        queued from it (one per [section] declaring its own driver_name).
 *
 * The file is parsed while the config tree is walked only to queue its
 * drivers, then the parsed INI is released again and only the path is kept.
 * It is parsed once more when the first of its drivers is created, and stays
 * parsed while the following drivers come from the same file; it is released
 * as soon as a driver from another file is configured or its last driver is
 * done (see acquire_config_file()) - at most one file is parsed at a time.
 * A parsed INI costs several times the size of the file in small heap
 * blocks, and the walk happens before any driver - e.g. external RAM - is
 * configured: keeping every file parsed until its driver's turn filled and
 * fragmented the main heap at the worst possible time.
 */
typedef struct
{
    char* path;             // Config file path (owned)
    dmini_context_t ctx;    // Parsed INI while a driver of this file is being configured, else NULL
    int refcount;           // Number of pending_driver_t entries not configured yet
} config_file_entry_t;

/**
 * @brief A driver configuration discovered while walking the config tree, waiting
 *        to be applied. Configuration is deferred so that `driver_order` and
 *        inter-module dependencies (as reported by dmod) can be resolved across
 *        the whole config tree before any driver is actually created.
 */
typedef struct
{
    char module_name[DMOD_MAX_MODULE_NAME_LENGTH];   // Driver module to configure
    char section_name[DMOD_MAX_MODULE_NAME_LENGTH];  // Section within config_ctx (only if has_section)
    bool has_section;                                // Whether section_name is a real INI section
    config_file_entry_t* file_entry;                  // Shared config file this entry was queued from
    int driver_order;                                 // Explicit ordering group (default 0)
    bool configured;                                  // Already turned into a driver_node_t
    bool configuring;                                 // Cycle guard while resolving dependencies
} pending_driver_t;

/**
 * @brief File handle structure for file operations
 */
typedef struct
{
    driver_node_t* driver;      // Driver associated with this file
    void* driver_handle;        // Driver device handle
    const char* path;           // File path
    int mode;                   // File open mode
    int attr;                   // File attributes
    dmfsi_offset_t offset;      // Current byte offset within the device

    // The driver's functions, resolved once at open: Dmod_GetDifFunction()
    // compares signatures, too slow for every read and write (an audio
    // stream writes hundreds of times a second). NULL: not implemented.
    dmod_dmdrvi_read_t  dmdrvi_read;
    dmod_dmdrvi_write_t dmdrvi_write;
    dmod_dmdrvi_ioctl_t dmdrvi_ioctl;
    dmod_dmdrvi_flush_t dmdrvi_flush;
} file_handle_t;

/**
 * @brief File system context structure
 */
struct dmfsi_context
{
    uint32_t    magic;
    char* config_path;          // Path with the configuration files
    dmlist_context_t* drivers;  // List of loaded drivers
    uint64_t generation;
    unsigned worker_refs;        // Active unlocked worker operations; guarded by g_devfs_mutex.
    bool stopping;
    dmosi_semaphore_t workers_idle;
    bool ready;                 // True once dmfsi_dmdevfs_mounted() has been called by the mounter
    path_t mount_path;          // This mount's own absolute path, valid once `ready` is true
    dmlist_context_t* config_dirs; // Mount points (owned char*) whose configuration directory is loaded into this
                                    // mount; only used on the hot-plug worker thread (see process_config_dir())
    driver_node_t* control;     // What the mount's root ("/", i.e. "/dev" itself) opens: a built-in node without
                                 // a driver that answers the DMDEVFS_IOCTL_* commands. Never in `drivers`.
};

/**
 * @brief Registry of all live dmdevfs mounts (struct dmfsi_context*)
 *
 * dmdrvi_device_available()/dmdrvi_device_unavailable() are MAL callbacks
 * invoked by a driver with only its dmdrvi_context_t - not the dmfsi_context_t
 * of the dmdevfs mount that created it. This registry lets those callbacks find
 * the right mount (and driver_node_t) to update.
 */
static dmlist_context_t* g_dmdevfs_mounts = NULL;
static uint64_t g_mount_generation;

/**
 * @brief Guards g_dmdevfs_mounts and every mount's ctx->drivers list against
 *        concurrent access between the hot-plug worker thread and callers of
 *        the dmfsi DIF functions (potentially arriving through dmvfs, which
 *        holds its own mutex around the dispatch).
 *
 * Kept to the smallest possible critical sections and NEVER held across a
 * DMOD_LOG_* call or a call into driver code: logging can end up writing to a
 * file through dmvfs, which would need dmvfs's mutex while we hold ours - and
 * a dmvfs-side caller blocked on this very mutex (already holding dmvfs's)
 * would deadlock against it.
 */
static dmosi_mutex_t g_devfs_mutex = NULL;

/**
 * @brief Queue and worker thread that process hot-plug events out of MAL
 *        callback context (see dmdrvi_device_available()/_unavailable())
 *
 * g_hotplug_events holds pending hotplug_event_t* entries (FIFO via
 * dmlist_push_back()/dmlist_pop_front()) and is guarded by g_hotplug_mutex,
 * since dmlist itself is not thread-safe and entries are pushed from
 * whichever thread a driver calls dmdrvi_device_available()/_unavailable()
 * from while they're popped on g_hotplug_thread. g_hotplug_semaphore has one
 * count per pending entry, so the worker thread can block until there is
 * something to do instead of polling the list.
 */
static dmlist_context_t*  g_hotplug_events    = NULL;
static dmosi_mutex_t      g_hotplug_mutex     = NULL;
static dmosi_semaphore_t  g_hotplug_semaphore = NULL;
static dmosi_process_t    g_hotplug_process   = NULL;
static dmosi_thread_t     g_hotplug_thread    = NULL;


// ============================================================================
//                      Local prototypes
// ============================================================================
static int configure_drivers(dmfsi_context_t ctx, const char* driver_name, const char* config_path);
static int collect_driver_configs(dmlist_context_t* pending, dmlist_context_t* config_files, const char* driver_name, const char* config_path);
static int collect_section_driver_configs(dmlist_context_t* pending, config_file_entry_t* file_entry);
static bool add_pending_driver(dmlist_context_t* pending, const char* module_name, config_file_entry_t* file_entry, const char* section_name, int driver_order);
static void release_config_file_ref(config_file_entry_t* file_entry);
static dmini_context_t acquire_config_file(dmlist_context_t* pending, config_file_entry_t* file_entry);
static void release_config_file(config_file_entry_t* file_entry);
static int configure_pending_drivers(dmfsi_context_t ctx, dmlist_context_t* pending);
static bool configure_pending_entry(dmfsi_context_t ctx, dmlist_context_t* pending, pending_driver_t* entry);
static bool configure_required_dependencies(dmfsi_context_t ctx, dmlist_context_t* pending, pending_driver_t* entry);
static driver_node_t* configure_driver(const char* driver_name, dmini_context_t config_ctx, const char* section_name);
static int unconfigure_drivers(dmfsi_context_t ctx);
static driver_node_t* create_builtin_null_device(void);
static driver_node_t* create_builtin_control_node(void);
static driver_node_t* ref_control_node( dmfsi_context_t ctx );
static driver_node_t* create_builtin_devkey_device(const char* secret, size_t size);
static bool is_file(const char* path);
static bool is_driver( const char* name);
static void read_base_name(const char* path, char* base_name, size_t name_size);
static void read_dir_name_from_path(const char* path, char* dir_name, size_t name_size);
static void read_next_subdir_name(const char* base_path, const char* full_path, char* dir_name, size_t name_size);
static dmini_context_t read_driver_for_config(const char* config_path, char* driver_name, size_t name_size, const char* default_driver);
static Dmod_Context_t* prepare_driver_module(const char* driver_name, bool* was_loaded, bool* was_enabled);
static void cleanup_driver_module(const char* driver_name, bool was_loaded, bool was_enabled);
static int read_driver_parent_directory( const driver_node_t* node, char* path_buffer, size_t buffer_size );
static int read_driver_node_path( const driver_node_t* node, char* path_buffer, size_t buffer_size );
static int compare_paths_ignore_trailing_slash( const char* path1, const char* path2 );
static int compare_driver_directory( const void* data, const void* user_data );
static int compare_driver_node_path( const void* data, const void* user_data );
static int compare_driver(const void* data, const void* user_data );
static bool is_directory( dmfsi_context_t ctx, const char* path );
static driver_node_t* get_next_driver_node( dmfsi_context_t ctx, driver_node_t* current, const char* dir_path );

static driver_node_t* find_driver_node( dmfsi_context_t ctx, const char* path );
static driver_node_t* find_and_ref_driver_node( dmfsi_context_t ctx, const char* path );
static void release_driver_node_ref( driver_node_t* node );
static int driver_stat( driver_node_t* context, const char* path, dmdrvi_stat_t* stat );
static bool dev_num_equal( const dmdrvi_dev_num_t* a, const dmdrvi_dev_num_t* b );
static int compare_driver_context( const void* data, const void* user_data );
static int compare_dynamic_device( const void* data, const void* user_data );
static int compare_mount_context( const void* data, const void* user_data );
static int compare_mount_owns_context( const void* data, const void* user_data );
static int compare_mount_owns_dynamic_device( const void* data, const void* user_data );
static int build_absolute_path( const char* mount_path, const char* node_path, char* out, size_t out_size );
static int get_friend( dmfsi_context_t mount, driver_node_t* node, dmdrvi_devfs_friend_t* arg );
static void notify_driver_path_ready( const char* mount_path, driver_node_t* node );
static void report_node_ready( const char* mount_path, driver_node_t* node );
static uint8_t read_report_mask( dmini_context_t config_ctx, const char* section_name, const char* driver_name );
static void report_node_added( const char* abs_path, driver_node_t* node );
static void report_node_removed( driver_node_t* node );
static bool map_node_offset( const driver_node_t* node, dmfsi_offset_t offset, size_t* size, dmdrvi_offset_t* device_offset );
static int write_to_driver( file_handle_t* handle, const void* buffer, size_t size, dmdrvi_ssize_t* bytes_written );
static int partition_ioctl( file_handle_t* handle, dmod_dmdrvi_ioctl_t dmdrvi_ioctl, int request, void* arg );
static int get_group( driver_node_t* node, dmdrvi_devfs_group_t* arg );
static void scan_partitions( dmfsi_context_t mount, const char* mount_path, driver_node_t* node );
static void remove_partitions_of( dmfsi_context_t mount, const dynamic_device_lookup_t* lookup );
static bool notify_all_drivers_path_ready( void* data, void* user_data );
static void notify_friends_about_node( dmfsi_context_t mount, driver_node_t* node, dmdrvi_dev_state_t state );
static void notify_node_about_friends( dmfsi_context_t mount, driver_node_t* node );
static bool notify_friend_recipient( void* data, void* user_data );
static bool notify_all_friends_ready( void* data, void* user_data );
static void free_driver_node( driver_node_t* node );
static void hotplug_worker_thread( void* arg );
static bool queue_hotplug_event( dmdrvi_context_t context, const dmdrvi_dev_num_t* dev_num, bool available );
static void process_device_available( dmdrvi_context_t context, const dmdrvi_dev_num_t* dev_num );
static void process_device_unavailable( dmdrvi_context_t context, const dmdrvi_dev_num_t* dev_num );
static void process_mount_ready( dmfsi_context_t mount, uint64_t generation );
static int queue_config_dir_event( dmfsi_context_t mount, const char* mount_point, bool add );
static void process_config_dir( dmfsi_context_t mount, uint64_t generation, const char* mount_point, bool add );
static int control_ioctl( dmfsi_context_t ctx, int request, void* arg );
static void destroy_config_dirs( dmlist_context_t* config_dirs );

// ============================================================================
//                      Module Interface Implementation
// ============================================================================

/**
 * @brief Module pre-initialization (optional)
 */
void dmod_preinit(void)
{
    // Nothing to do
}

/**
 * @brief Module initialization
 */
int dmod_init(const Dmod_Config_t *Config)
{
    g_dmdevfs_mounts    = dmlist_create();
    g_devfs_mutex       = dmosi_mutex_create(false);
    g_hotplug_events    = dmlist_create();
    g_hotplug_mutex     = dmosi_mutex_create(false);
    g_hotplug_semaphore = dmosi_semaphore_create(0, UINT32_MAX);
    if (g_dmdevfs_mounts == NULL || g_devfs_mutex == NULL || g_hotplug_events == NULL ||
        g_hotplug_mutex == NULL || g_hotplug_semaphore == NULL)
    {
        DMOD_LOG_ERROR("Failed to allocate hot-plug support resources\n");
        return -1;
    }

    // Own process (rather than NULL/"current process") so the worker thread is
    // grouped under an identity that actually represents it - not whatever
    // process happened to be current on the thread that loaded this module.
    g_hotplug_process = dmosi_process_create(DMDEVFS_HOTPLUG_THREAD_NAME, DMOD_MODULE_NAME, NULL);
    if (g_hotplug_process == NULL)
    {
        DMOD_LOG_ERROR("Failed to create hot-plug worker process\n");
        return -1;
    }

    g_hotplug_thread = dmosi_thread_create(hotplug_worker_thread, NULL,
        DMDEVFS_HOTPLUG_THREAD_PRIORITY, DMDEVFS_HOTPLUG_THREAD_STACK_SIZE,
        DMDEVFS_HOTPLUG_THREAD_NAME, g_hotplug_process);
    if (g_hotplug_thread == NULL)
    {
        DMOD_LOG_ERROR("Failed to start hot-plug worker thread\n");
        return -1;
    }

    return 0;
}

/**
 * @brief Module deinitialization
 */
int dmod_deinit(void)
{
    if (g_hotplug_thread != NULL)
    {
        // Wake the worker with a shutdown sentinel (context == NULL) and wait
        // for it to exit before tearing down the resources it uses.
        hotplug_event_t* stop_event = Dmod_Malloc(sizeof(hotplug_event_t));
        if (stop_event != NULL)
        {
            stop_event->context = NULL;
            stop_event->mounted = NULL;
            stop_event->config_dir = NULL;

            dmosi_mutex_lock(g_hotplug_mutex);
            dmlist_push_back(g_hotplug_events, stop_event);
            dmosi_mutex_unlock(g_hotplug_mutex);
            dmosi_semaphore_post(g_hotplug_semaphore, 1);
        }
        dmosi_thread_join(g_hotplug_thread);
        dmosi_thread_destroy(g_hotplug_thread);
        g_hotplug_thread = NULL;
    }

    if (g_hotplug_process != NULL)
    {
        dmosi_process_destroy(g_hotplug_process);
        g_hotplug_process = NULL;
    }

    dmlist_destroy(g_hotplug_events);
    g_hotplug_events = NULL;
    dmosi_semaphore_destroy(g_hotplug_semaphore);
    g_hotplug_semaphore = NULL;
    dmosi_mutex_destroy(g_hotplug_mutex);
    g_hotplug_mutex = NULL;
    dmosi_mutex_destroy(g_devfs_mutex);
    g_devfs_mutex = NULL;
    dmlist_destroy(g_dmdevfs_mounts);
    g_dmdevfs_mounts = NULL;
    return 0;
}

// ============================================================================
//                      DMFSI Interface Implementation
// ============================================================================

/* Retain under g_devfs_mutex after a registry lookup, before invoking driver
 * code without that mutex. Unmount removes the registry entry first and waits
 * for the last active worker to finish before freeing any driver or list. */
static void retain_worker_mount_locked(dmfsi_context_t mount)
{
    ++mount->worker_refs;
}

static void release_worker_mount(dmfsi_context_t mount)
{
    dmosi_mutex_lock(g_devfs_mutex);
    if (--mount->worker_refs == 0 && mount->stopping)
    {
        // Post before dropping the lock: unmount may destroy the semaphore
        // as soon as its wait completes. Do not access mount after this post.
        dmosi_semaphore_post(mount->workers_idle, 1);
    }
    dmosi_mutex_unlock(g_devfs_mutex);
}

static void detach_mount_and_wait(dmfsi_context_t mount)
{
    dmosi_mutex_lock(g_devfs_mutex);
    dmlist_remove(g_dmdevfs_mounts, mount, compare_mount_context);
    mount->stopping = true;
    bool busy = mount->worker_refs != 0;
    dmosi_mutex_unlock(g_devfs_mutex);
    if (busy)
    {
        dmosi_semaphore_wait(mount->workers_idle, 1, -1);
    }
}

/**
 * @brief Initialize the file system
 */
dmod_dmfsi_dif_api_declaration( 1.0, dmdevfs, dmfsi_context_t, _init, (const char* config) )
{
    if(config == NULL)
    {
        DMOD_LOG_ERROR("Config path is NULL\n");
        return NULL;
    }

    if(strlen(config) == 0 || config[0] == ',')
    {
        DMOD_LOG_ERROR("Config path is empty\n");
        return NULL;
    }

    dmfsi_context_t ctx = Dmod_Malloc(sizeof(struct dmfsi_context));
    if (ctx == NULL)
    {
        DMOD_LOG_ERROR("Failed to allocate memory for context\n");
        return NULL;
    }
    
    // "<config path>[,<device secret>]": the secret is whatever follows the FIRST comma
    // (it may contain commas itself). It is not kept in the configuration path, not
    // logged, and the caller's string is the caller's to wipe.
    const char* secret = config;
    while(*secret != '\0' && *secret != ',')
    {
        secret++;
    }
    size_t path_length = (size_t)(secret - config);
    if(*secret == '\0')
    {
        secret = NULL;
    }
    size_t secret_length = 0;
    if(secret != NULL)
    {
        secret++;
        secret_length = strlen(secret);
        if(secret_length > DMDEVFS_DEVKEY_MAX_SIZE)
        {
            DMOD_LOG_ERROR("The device secret is longer than %d bytes - ignored\n", DMDEVFS_DEVKEY_MAX_SIZE);
            secret_length = 0;
        }
    }

    ctx->magic = DMDEVFS_CONTEXT_MAGIC;
    ctx->config_path = Dmod_Malloc(path_length + 1);
    if(ctx->config_path != NULL)
    {
        memcpy(ctx->config_path, config, path_length);
        ctx->config_path[path_length] = '\0';
    }
    ctx->drivers = dmlist_create();
    ctx->config_dirs = dmlist_create();
    ctx->worker_refs = 0;
    ctx->stopping = false;
    ctx->workers_idle = dmosi_semaphore_create(0, 1);
    if (ctx->config_path == NULL || ctx->drivers == NULL || ctx->config_dirs == NULL || ctx->workers_idle == NULL)
    {
        if (ctx->workers_idle != NULL) dmosi_semaphore_destroy(ctx->workers_idle);
        if (ctx->drivers != NULL) dmlist_destroy(ctx->drivers);
        if (ctx->config_dirs != NULL) dmlist_destroy(ctx->config_dirs);
        Dmod_Free(ctx->config_path);
        Dmod_Free(ctx);
        return NULL;
    }
    ctx->ready = false;
    ctx->mount_path[0] = '\0';

    // The mount's root, see dmfsi_context::control - NULL (and the root not openable) when out of memory
    ctx->control = create_builtin_control_node();

    // Always present, regardless of configuration - see DMDEVFS_NULL_DEVICE_NAME.
    driver_node_t* null_device = create_builtin_null_device();
    if (null_device != NULL && !dmlist_push_back(ctx->drivers, null_device))
    {
        DMOD_LOG_ERROR("Failed to register built-in null device\n");
        Dmod_Free(null_device);
    }

    // The device secret, when the platform gave one
    if(secret_length > 0)
    {
        driver_node_t* devkey_device = create_builtin_devkey_device(secret, secret_length);
        if (devkey_device != NULL && !dmlist_push_back(ctx->drivers, devkey_device))
        {
            DMOD_LOG_ERROR("Failed to register the device secret node\n");
            free_driver_node(devkey_device);
        }
    }

    // Registered before configuring any driver (rather than after, as
    // before) so that dmdrvi_device_available()/_unavailable() can find this
    // mount even while a driver's own dmdrvi_create() is still running as
    // part of configure_drivers() below.
    dmosi_mutex_lock(g_devfs_mutex);
    ctx->generation = g_mount_generation == UINT64_MAX ? 0 : ++g_mount_generation;
    bool registered = ctx->generation != 0 && dmlist_push_back(g_dmdevfs_mounts, ctx);
    dmosi_mutex_unlock(g_devfs_mutex);
    if (!registered)
    {
        DMOD_LOG_ERROR("Failed to register mount for hot-plug notifications\n");
    }

    int res = registered ? configure_drivers(ctx, NULL, ctx->config_path) : DMFSI_ERR_GENERAL;
    if (res != DMFSI_OK)
    {
        DMOD_LOG_ERROR("Failed to configure drivers\n");
        detach_mount_and_wait(ctx);
        unconfigure_drivers(ctx);
        free_driver_node(ctx->control);
        dmosi_semaphore_destroy(ctx->workers_idle);
        dmlist_destroy(ctx->drivers);
        destroy_config_dirs(ctx->config_dirs);
        Dmod_Free(ctx->config_path);
        Dmod_Free(ctx);
        return NULL;
    }

    return ctx;
}

/**
 * @brief Validate the file system context
 */
dmod_dmfsi_dif_api_declaration( 1.0, dmdevfs, int, _context_is_valid, (dmfsi_context_t ctx) )
{
    return (ctx && ctx->magic == DMDEVFS_CONTEXT_MAGIC) ? 1 : 0;
}

/**
 * @brief Deinitialize the file system
 */
dmod_dmfsi_dif_api_declaration( 1.0, dmdevfs, int, _deinit, (dmfsi_context_t ctx) )
{
    if (!dmfsi_dmdevfs_context_is_valid(ctx))
    {
        DMOD_LOG_ERROR("Invalid context in deinit\n");
        return DMFSI_ERR_INVALID;
    }

    detach_mount_and_wait(ctx);
    unconfigure_drivers(ctx);
    free_driver_node(ctx->control);
    dmosi_semaphore_destroy(ctx->workers_idle);
    dmlist_destroy(ctx->drivers);
    destroy_config_dirs(ctx->config_dirs);
    Dmod_Free(ctx->config_path);
    Dmod_Free(ctx);
    return DMFSI_OK;
}

/* dmfsi encodes RDWR as RDONLY|WRONLY (3), while dmdrvi has a
 * separate RDWR bit (4). Translate at this interface boundary, retaining
 * the non-access flags that were already forwarded to drivers. */
static int driver_open_mode(int mode)
{
    int access = mode & (DMFSI_O_RDONLY | DMFSI_O_WRONLY);
    int extra = mode & ~(DMFSI_O_RDONLY | DMFSI_O_WRONLY);
    switch (access)
    {
        case DMFSI_O_RDONLY: return extra | DMDRVI_O_RDONLY;
        case DMFSI_O_WRONLY: return extra | DMDRVI_O_WRONLY;
        case DMFSI_O_RDWR: return extra | DMDRVI_O_RDWR;
        default: return -1;
    }
}

/**
 * @brief Open a file
 */
dmod_dmfsi_dif_api_declaration( 1.0, dmdevfs, int, _fopen, (dmfsi_context_t ctx, void** fp, const char* path, int mode, int attr) )
{
    if(dmfsi_dmdevfs_context_is_valid(ctx) == 0)
    {
        DMOD_LOG_ERROR("Invalid context in fopen\n");
        return DMFSI_ERR_INVALID;
    }
    
    if(fp == NULL || path == NULL)
    {
        DMOD_LOG_ERROR("NULL pointer in fopen\n");
        return DMFSI_ERR_INVALID;
    }
    
    *fp = NULL;
    int driver_mode = driver_open_mode(mode);
    if (driver_mode < 0) return DMFSI_ERR_INVALID;

    // Find the driver node for this file, taking a reference on it so it
    // cannot be freed out from under this handle by a concurrent
    // process_device_unavailable() - see find_and_ref_driver_node().
    driver_node_t* driver_node = strcmp(path, ROOT_DIRECTORY_NAME) == 0 ? ref_control_node(ctx)
                                                                         : find_and_ref_driver_node(ctx, path);
    if(driver_node == NULL)
    {
        DMOD_LOG_ERROR("File not found: %s\n", path);
        return DMFSI_ERR_NOT_FOUND;
    }

    // Create file handle
    file_handle_t* handle = Dmod_Malloc(sizeof(file_handle_t));
    if(handle == NULL)
    {
        DMOD_LOG_ERROR("Failed to allocate memory for file handle\n");
        release_driver_node_ref(driver_node);
        return DMFSI_ERR_GENERAL;
    }
    memset(handle, 0, sizeof(*handle));

    if(driver_node->is_builtin)
    {
        // No driver module to open a handle through - the handle itself
        // (already a unique, non-NULL pointer) doubles as the sentinel value.
        handle->driver_handle = handle;
    }
    else
    {
        // Get the dmdrvi_open function
        dmod_dmdrvi_open_t dmdrvi_open = Dmod_GetDifFunction(driver_node->driver, dmod_dmdrvi_open_sig);
        if(dmdrvi_open == NULL)
        {
            DMOD_LOG_ERROR("Driver does not implement dmdrvi_open\n");
            Dmod_Free(handle);
            release_driver_node_ref(driver_node);
            return DMFSI_ERR_NOT_FOUND;
        }

        // Open the device through the driver, identifying which device within the
        // context this is (the context's own device, or a hot-plugged sub-device)
        handle->driver_handle = dmdrvi_open(driver_node->driver_context, driver_mode, &driver_node->dev_num);
        if(handle->driver_handle == NULL)
        {
            DMOD_LOG_ERROR("Driver failed to open device: %s\n", path);
            Dmod_Free(handle);
            release_driver_node_ref(driver_node);
            return DMFSI_ERR_GENERAL;
        }
        handle->dmdrvi_read  = Dmod_GetDifFunction(driver_node->driver, dmod_dmdrvi_read_sig);
        handle->dmdrvi_write = Dmod_GetDifFunction(driver_node->driver, dmod_dmdrvi_write_sig);
        handle->dmdrvi_ioctl = Dmod_GetDifFunction(driver_node->driver, dmod_dmdrvi_ioctl_sig);
        handle->dmdrvi_flush = Dmod_GetDifFunction(driver_node->driver, dmod_dmdrvi_flush_sig);
    }

    handle->driver = driver_node;
    handle->path = Dmod_StrDup(path);
    handle->mode = mode;
    handle->attr = attr;
    handle->offset = 0;
    
    *fp = handle;
    return DMFSI_OK;
}

/**
 * @brief Close a file
 */
dmod_dmfsi_dif_api_declaration( 1.0, dmdevfs, int, _fclose, (dmfsi_context_t ctx, void* fp) )
{
    if(dmfsi_dmdevfs_context_is_valid(ctx) == 0)
    {
        DMOD_LOG_ERROR("Invalid context in fclose\n");
        return DMFSI_ERR_INVALID;
    }
    
    if(fp == NULL)
    {
        DMOD_LOG_ERROR("NULL file pointer in fclose\n");
        return DMFSI_ERR_INVALID;
    }
    
    file_handle_t* handle = (file_handle_t*)fp;

    if(!handle->driver->is_builtin)
    {
        // Get the dmdrvi_close function
        dmod_dmdrvi_close_t dmdrvi_close = Dmod_GetDifFunction(handle->driver->driver, dmod_dmdrvi_close_sig);
        if(dmdrvi_close != NULL)
        {
            dmdrvi_close(handle->driver->driver_context, handle->driver_handle);
        }
    }

    // Release the reference find_and_ref_driver_node() took in fopen() - if
    // process_device_unavailable() already removed this node and this was
    // the last handle still open on it, this is what actually frees it.
    release_driver_node_ref(handle->driver);

    // Free the path string that was duplicated in fopen
    if(handle->path)
    {
        Dmod_Free((void*)handle->path);
    }

    Dmod_Free(handle);
    return DMFSI_OK;
}

/**
 * @brief Read from a file
 */
dmod_dmfsi_dif_api_declaration( 1.0, dmdevfs, int, _fread, (dmfsi_context_t ctx, void* fp, void* buffer, size_t size, size_t* read) )
{
    if(dmfsi_dmdevfs_context_is_valid(ctx) == 0)
    {
        DMOD_LOG_ERROR("Invalid context in fread\n");
        if(read) *read = 0;
        return DMFSI_ERR_INVALID;
    }
    
    if(fp == NULL || buffer == NULL)
    {
        if(read) *read = 0;
        return DMFSI_ERR_INVALID;
    }
    
    file_handle_t* handle = (file_handle_t*)fp;

    dmdrvi_ssize_t bytes_read;
    if(handle->driver->is_devkey)
    {
        // The device secret: a read-only file
        size_t secret_size = handle->driver->secret_size;
        size_t at = (handle->offset < 0) ? 0 : (size_t)handle->offset;
        if(at > secret_size)
        {
            at = secret_size;
        }
        size_t n = (size < secret_size - at) ? size : secret_size - at;
        memcpy(buffer, handle->driver->secret + at, n);
        bytes_read = (dmdrvi_ssize_t)n;
    }
    else if(handle->driver->is_builtin)
    {
        // /dev/null: always at EOF
        bytes_read = 0;
    }
    else
    {
        dmod_dmdrvi_read_t dmdrvi_read = handle->dmdrvi_read;
        if(dmdrvi_read == NULL)
        {
            DMOD_LOG_ERROR("Driver does not implement dmdrvi_read\n");
            if(read) *read = 0;
            return DMFSI_ERR_NOT_FOUND;
        }

        // A partition is a window onto its parent device: shift, clip, EOF at its end.
        size_t request = size;
        dmdrvi_offset_t device_offset = 0;
        // dmdrvi_read (2.0) returns bytes read, zero at EOF, or a negative errno
        bytes_read = map_node_offset(handle->driver, handle->offset, &request, &device_offset)
                   ? dmdrvi_read(handle->driver->driver_context, handle->driver_handle, buffer, request, device_offset)
                   : 0;
        if(bytes_read < 0)
        {
            if(read) *read = 0;
            return DMFSI_ERR_GENERAL;
        }
    }
    if(read) *read = (size_t)bytes_read;
    handle->offset += bytes_read;

    return DMFSI_OK;
}

/**
 * @brief Write to a file
 */
dmod_dmfsi_dif_api_declaration( 1.0, dmdevfs, int, _fwrite, (dmfsi_context_t ctx, void* fp, const void* buffer, size_t size, size_t* written) )
{
    if(dmfsi_dmdevfs_context_is_valid(ctx) == 0)
    {
        DMOD_LOG_ERROR("Invalid context in fwrite\n");
        if(written) *written = 0;
        return DMFSI_ERR_INVALID;
    }
    
    if(fp == NULL || buffer == NULL)
    {
        if(written) *written = 0;
        return DMFSI_ERR_INVALID;
    }
    
    file_handle_t* handle = (file_handle_t*)fp;

    if(handle->driver->is_devkey)
    {
        // The device secret is read-only
        if(written) *written = 0;
        return DMFSI_ERR_INVALID;
    }

    dmdrvi_ssize_t bytes_written = (dmdrvi_ssize_t)size;   // /dev/null: silently discard the data, report it all as written
    int result = handle->driver->is_builtin ? DMFSI_OK : write_to_driver(handle, buffer, size, &bytes_written);
    if(result != DMFSI_OK)
    {
        if(written) *written = 0;
        return result;
    }
    if(written) *written = (size_t)bytes_written;
    handle->offset += bytes_written;

    return DMFSI_OK;
}

/**
 * @brief Seek to a position in a file
 */
dmod_dmfsi_dif_api_declaration( 2.0, dmdevfs, dmfsi_offset_t, _lseek, (dmfsi_context_t ctx, void* fp, dmfsi_offset_t offset, int whence) )
{
    if(dmfsi_dmdevfs_context_is_valid(ctx) == 0)
    {
        DMOD_LOG_ERROR("Invalid context in lseek\n");
        return DMFSI_ERR_INVALID;
    }
    
    if(fp == NULL)
    {
        return DMFSI_ERR_INVALID;
    }
    
    file_handle_t* handle = (file_handle_t*)fp;
    dmfsi_offset_t new_offset;

    if(whence == DMFSI_SEEK_SET)
    {
        new_offset = offset;
    }
    else if(whence == DMFSI_SEEK_CUR)
    {
        new_offset = handle->offset + offset;
    }
    else if(whence == DMFSI_SEEK_END)
    {
        dmdrvi_stat_t stat = {0};
        int result = driver_stat(handle->driver, handle->path, &stat);
        if(result != 0)
        {
            DMOD_LOG_ERROR("lseek SEEK_END: failed to get file size\n");
            return DMFSI_ERR_GENERAL;
        }
        new_offset = (dmfsi_offset_t)stat.size + offset;
    }
    else
    {
        DMOD_LOG_ERROR("lseek: invalid whence value %d\n", whence);
        return DMFSI_ERR_INVALID;
    }

    if(new_offset < 0)
    {
        DMOD_LOG_ERROR("lseek: resulting offset is negative\n");
        return DMFSI_ERR_INVALID;
    }

    handle->offset = new_offset;
    return new_offset;
}

/**
 * @brief Perform I/O control operation
 */
dmod_dmfsi_dif_api_declaration( 1.0, dmdevfs, int, _ioctl, (dmfsi_context_t ctx, void* fp, int request, void* arg) )
{
    if(dmfsi_dmdevfs_context_is_valid(ctx) == 0)
    {
        DMOD_LOG_ERROR("Invalid context in ioctl\n");
        return DMFSI_ERR_INVALID;
    }

    if(fp == NULL)
    {
        return DMFSI_ERR_INVALID;
    }

    file_handle_t* handle = (file_handle_t*)fp;

    // The mount's root: the DMDEVFS_IOCTL_* commands
    if(handle->driver == ctx->control)
    {
        return control_ioctl(ctx, request, arg);
    }

    // Device file system commands are answered here, never by the driver
    if(request == DMDRVI_IOCTL_DEVFS_GET_FRIEND)
    {
        return get_friend(ctx, handle->driver, (dmdrvi_devfs_friend_t*)arg);
    }
    if(request == DMDRVI_IOCTL_DEVFS_GET_GROUP)
    {
        return get_group(handle->driver, (dmdrvi_devfs_group_t*)arg);
    }

    if(handle->driver->is_builtin)
    {
        // No driver module behind a built-in device to carry out an ioctl
        return DMFSI_ERR_NOT_FOUND;
    }

    dmod_dmdrvi_ioctl_t dmdrvi_ioctl = handle->dmdrvi_ioctl;
    if(dmdrvi_ioctl == NULL)
    {
        DMOD_LOG_ERROR("Driver does not implement dmdrvi_ioctl\n");
        return DMFSI_ERR_NOT_FOUND;
    }

    if(handle->driver->is_partition)
    {
        return partition_ioctl(handle, dmdrvi_ioctl, request, arg);
    }

    /* ioctl belongs to the driver: preserve its negative errno for callers. */
    return dmdrvi_ioctl(handle->driver->driver_context, handle->driver_handle, request, arg);
}

/**
 * @brief Get current position in a file
 */
dmod_dmfsi_dif_api_declaration( 2.0, dmdevfs, dmfsi_offset_t, _tell, (dmfsi_context_t ctx, void* fp) )
{
    if(dmfsi_dmdevfs_context_is_valid(ctx) == 0)
    {
        DMOD_LOG_ERROR("Invalid context in tell\n");
        return -1;
    }
    
    if(fp == NULL)
    {
        return -1;
    }
    
    file_handle_t* handle = (file_handle_t*)fp;
    return handle->offset;
}

/**
 * @brief Check if at end of file
 * @note EOF is determined by comparing the current offset against the file size
 *       reported by the driver. If file size is unavailable, 0 (not at EOF) is
 *       returned as EOF cannot be determined.
 */
dmod_dmfsi_dif_api_declaration( 1.0, dmdevfs, int, _eof, (dmfsi_context_t ctx, void* fp) )
{
    if(dmfsi_dmdevfs_context_is_valid(ctx) == 0)
    {
        DMOD_LOG_ERROR("Invalid context in eof\n");
        return 1;
    }
    
    if(fp == NULL)
    {
        return 1;
    }
    
    file_handle_t* handle = (file_handle_t*)fp;
    
    // Compare current offset against file size reported by driver
    dmdrvi_stat_t stat = {0};
    int result = driver_stat(handle->driver, handle->path, &stat);
    if(result == 0)
    {
        return ((dmdrvi_size_t)handle->offset >= stat.size) ? 1 : 0;
    }
    
    // Size not available - cannot determine EOF
    return 0;
}

/**
 * @brief Get file size
 * @note Device drivers represent devices, not files with fixed sizes. Use stat for size info.
 */
dmod_dmfsi_dif_api_declaration( 1.0, dmdevfs, dmfsi_size_t, _size, (dmfsi_context_t ctx, void* fp) )
{
    if(dmfsi_dmdevfs_context_is_valid(ctx) == 0)
    {
        DMOD_LOG_ERROR("Invalid context in size\n");
        return -1;
    }
    
    if(fp == NULL)
    {
        return -1;
    }
    
    file_handle_t* handle = (file_handle_t*)fp;
    
    // Try to get size from stat if available
    dmdrvi_stat_t stat = {0};
    int result = driver_stat(handle->driver, handle->path, &stat);
    if(result == 0)
    {
        return (dmfsi_size_t)stat.size;
    }
    
    // Size not available for this device
    return -1;
}

/**
 * @brief Read a single character
 */
dmod_dmfsi_dif_api_declaration( 1.0, dmdevfs, int, _getc, (dmfsi_context_t ctx, void* fp) )
{
    if(dmfsi_dmdevfs_context_is_valid(ctx) == 0)
    {
        DMOD_LOG_ERROR("Invalid context in getc\n");
        return -1;
    }
    
    if(fp == NULL)
    {
        return -1;
    }
    
    unsigned char ch;
    size_t bytes_read = 0;
    
    int result = dmfsi_dmdevfs_fread(ctx, fp, &ch, 1, &bytes_read);
    if(result != DMFSI_OK || bytes_read != 1)
    {
        return -1;
    }
    
    return (int)ch;
}

/**
 * @brief Write a single character
 */
dmod_dmfsi_dif_api_declaration( 1.0, dmdevfs, int, _putc, (dmfsi_context_t ctx, void* fp, char c) )
{
    if(dmfsi_dmdevfs_context_is_valid(ctx) == 0)
    {
        DMOD_LOG_ERROR("Invalid context in putc\n");
        return -1;
    }
    
    if(fp == NULL)
    {
        return -1;
    }
    
    unsigned char ch = (unsigned char)c;
    size_t bytes_written = 0;
    
    int result = dmfsi_dmdevfs_fwrite(ctx, fp, &ch, 1, &bytes_written);
    if(result != DMFSI_OK || bytes_written != 1)
    {
        return -1;
    }
    
    return (int)ch;
}

/**
 * @brief Flush file buffers
 */
dmod_dmfsi_dif_api_declaration( 1.0, dmdevfs, int, _fflush, (dmfsi_context_t ctx, void* fp) )
{
    if(dmfsi_dmdevfs_context_is_valid(ctx) == 0)
    {
        DMOD_LOG_ERROR("Invalid context in fflush\n");
        return DMFSI_ERR_INVALID;
    }
    
    if(fp == NULL)
    {
        return DMFSI_ERR_INVALID;
    }
    
    file_handle_t* handle = (file_handle_t*)fp;

    if(handle->driver->is_builtin)
    {
        // Nothing to flush for a built-in device
        return DMFSI_OK;
    }

    dmod_dmdrvi_flush_t dmdrvi_flush = handle->dmdrvi_flush;
    if(dmdrvi_flush == NULL)
    {
        // Flush not supported by driver, return OK
        return DMFSI_OK;
    }
    
    int result = dmdrvi_flush(handle->driver->driver_context, handle->driver_handle);
    if(result != 0)
    {
        return DMFSI_ERR_GENERAL;
    }
    
    return DMFSI_OK;
}

/**
 * @brief Sync file to storage
 * @note For device drivers, sync/flush are equivalent operations
 */
dmod_dmfsi_dif_api_declaration( 1.0, dmdevfs, int, _sync, (dmfsi_context_t ctx, void* fp) )
{
    if(dmfsi_dmdevfs_context_is_valid(ctx) == 0)
    {
        DMOD_LOG_ERROR("Invalid context in sync\n");
        return DMFSI_ERR_INVALID;
    }
    
    if(fp == NULL)
    {
        return DMFSI_ERR_INVALID;
    }
    
    file_handle_t* handle = (file_handle_t*)fp;

    if(handle->driver->is_builtin)
    {
        // Nothing to sync for a built-in device
        return DMFSI_OK;
    }

    // (sync and flush are equivalent for devices)
    dmod_dmdrvi_flush_t dmdrvi_flush = handle->dmdrvi_flush;
    if(dmdrvi_flush == NULL)
    {
        // Sync not supported by driver, return OK
        return DMFSI_OK;
    }
    
    int result = dmdrvi_flush(handle->driver->driver_context, handle->driver_handle);
    if(result != 0)
    {
        return DMFSI_ERR_GENERAL;
    }
    
    return DMFSI_OK;
}

/**
 * @brief Open a directory
 */
dmod_dmfsi_dif_api_declaration( 1.0, dmdevfs, int, _opendir, (dmfsi_context_t ctx, void** dp, const char* path) )
{
    if(dmfsi_dmdevfs_context_is_valid(ctx) == 0)
    {
        DMOD_LOG_ERROR("Invalid context in opendir\n");
        return DMFSI_ERR_INVALID;
    }
    
    if (!is_directory(ctx, path))
    {
        // Check if the path is a file (device node)
        driver_node_t* driver_node = find_driver_node(ctx, path);
        if (driver_node != NULL)
        {
            // Path exists but is a file, not a directory
            return DMFSI_ERR_NOT_FOUND;
        }
        // Path doesn't exist at all
        // Not an error: libsystemd and devscan probe "<mount point>/cfg/..." in every mount, /dev included
        DMOD_LOG_VERBOSE("Directory not found: %s\n", path);
        return DMFSI_ERR_NOT_FOUND;
    }

    directory_node_t* dir_node = Dmod_Malloc(sizeof(directory_node_t));
    if (dir_node == NULL)
    {
        DMOD_LOG_ERROR("Failed to allocate memory for directory node\n");
        return DMFSI_ERR_GENERAL;
    }
    dir_node->driver = get_next_driver_node(ctx, NULL, path);
    dir_node->directory_path = Dmod_StrDup(path);
    
    *dp = dir_node;


    return DMFSI_OK;
}

/**
 * @brief Read directory entry
 */
dmod_dmfsi_dif_api_declaration( 2.0, dmdevfs, int, _readdir, (dmfsi_context_t ctx, void* dp, dmfsi_dir_entry_t* entry) )
{
    if(dmfsi_dmdevfs_context_is_valid(ctx) == 0)
    {
        DMOD_LOG_ERROR("Invalid context in readdir\n");
        return DMFSI_ERR_INVALID;
    }
    
    directory_node_t* dir_node = (directory_node_t*)dp;
    if (dir_node->driver == NULL)
    {
        return DMFSI_ERR_NOT_FOUND; // No more entries
    }
    driver_node_t* driver = dir_node->driver;

    path_t parent_dir;
    if (read_driver_parent_directory(dir_node->driver, parent_dir, sizeof(parent_dir)) != 0)
    {
        DMOD_LOG_ERROR("Failed to read parent directory for driver\n");
        return DMFSI_ERR_GENERAL;
    }

    bool file_should_be_listed = compare_paths_ignore_trailing_slash(dir_node->directory_path, parent_dir) == 0;
    if(file_should_be_listed)
    {
        // Extract basename from the full path for the directory entry
        read_base_name(driver->path, entry->name, sizeof(entry->name));
        
        dmdrvi_stat_t stat = {0};
        int res = driver_stat(driver, driver->path, &stat);
        if (res != 0)
        {
            DMOD_LOG_ERROR("Failed to get file stats for: %s\n", driver->path);
            return DMFSI_ERR_GENERAL;
        }

        entry->size = stat.size;
        entry->attr = stat.mode & ~DMFSI_ATTR_DIRECTORY;
    }
    else 
    {
        // Extract the immediate subdirectory name relative to the listing directory.
        // E.g. listing "/" with a driver whose parent is "dmgpio8/" yields "dmgpio8".
        read_next_subdir_name(dir_node->directory_path, parent_dir, entry->name, sizeof(entry->name));
        entry->size = 0;
        entry->attr = DMFSI_ATTR_DIRECTORY;
    }

    // Move to next driver for subsequent call.
    // When this entry is a directory, skip subsequent drivers that would emit
    // the same immediate subdirectory name to avoid duplicate directory entries.
    driver_node_t* next_driver = get_next_driver_node(ctx, driver, dir_node->directory_path);
    if (!file_should_be_listed)
    {
        while (next_driver != NULL)
        {
            path_t next_parent_dir;
            if (read_driver_parent_directory(next_driver, next_parent_dir, sizeof(next_parent_dir)) != 0)
            {
                DMOD_LOG_ERROR("Failed to read parent directory for next driver\n");
                return DMFSI_ERR_GENERAL;
            }

            bool next_is_file_in_listed_dir = compare_paths_ignore_trailing_slash(dir_node->directory_path, next_parent_dir) == 0;
            if (next_is_file_in_listed_dir)
            {
                break;
            }

            path_t next_subdir_name;
            read_next_subdir_name(dir_node->directory_path, next_parent_dir, next_subdir_name, sizeof(next_subdir_name));
            if (strcmp(next_subdir_name, entry->name) != 0)
            {
                break;
            }

            next_driver = get_next_driver_node(ctx, next_driver, dir_node->directory_path);
        }
    }
    dir_node->driver = next_driver;
    return DMFSI_OK;
}

/**
 * @brief Close a directory
 */
dmod_dmfsi_dif_api_declaration( 1.0, dmdevfs, int, _closedir, (dmfsi_context_t ctx, void* dp) )
{
    if(dmfsi_dmdevfs_context_is_valid(ctx) == 0)
    {
        DMOD_LOG_ERROR("Invalid context in closedir\n");
        return DMFSI_ERR_INVALID;
    }
    
    directory_node_t* dir_node = (directory_node_t*)dp;
    Dmod_Free(dir_node->directory_path);
    Dmod_Free(dir_node);
    return DMFSI_OK;
}

/**
 * @brief Create a directory
 */
dmod_dmfsi_dif_api_declaration( 1.0, dmdevfs, int, _mkdir, (dmfsi_context_t ctx, const char* path) )
{   
    return DMFSI_ERR_INVALID; // Not supported
}

/**
 * @brief Check if directory exists
 */
dmod_dmfsi_dif_api_declaration( 1.0, dmdevfs, int, _direxists, (dmfsi_context_t ctx, const char* path) )
{
    if(dmfsi_dmdevfs_context_is_valid(ctx) == 0)
    {
        DMOD_LOG_ERROR("Invalid context in direxists\n");
        return 0;
    }
    
    return is_directory(ctx, path) ? 1 : 0;
}

/**
 * @brief Get file/directory statistics
 */
dmod_dmfsi_dif_api_declaration( 2.0, dmdevfs, int, _stat, (dmfsi_context_t ctx, const char* path, dmfsi_stat_t* stat) )
{
    if(dmfsi_dmdevfs_context_is_valid(ctx) == 0)
    {
        DMOD_LOG_ERROR("Invalid context in stat\n");
        return DMFSI_ERR_INVALID;
    }
    
    driver_node_t* driver_node = find_driver_node(ctx, path);
    if (driver_node == NULL)
    {
        DMOD_LOG_ERROR("File not found in stat: %s\n", path);
        return DMFSI_ERR_NOT_FOUND;
    }

    dmdrvi_stat_t driver_stat_buf;
    int res = driver_stat(driver_node, path, &driver_stat_buf);
    if (res != 0)
    {
        DMOD_LOG_ERROR("Failed to get file stats for: %s\n", path);
        return DMFSI_ERR_GENERAL;
    }

    stat->size = driver_stat_buf.size;
    stat->attr = driver_stat_buf.mode;
    return DMFSI_OK;
}

/**
 * @brief Delete a file
 * @note Not supported for device drivers - devices cannot be deleted through filesystem operations
 */
dmod_dmfsi_dif_api_declaration( 1.0, dmdevfs, int, _unlink, (dmfsi_context_t ctx, const char* path) )
{
    if(dmfsi_dmdevfs_context_is_valid(ctx) == 0)
    {
        DMOD_LOG_ERROR("Invalid context in unlink\n");
        return DMFSI_ERR_INVALID;
    }
    
    if(path == NULL)
    {
        DMOD_LOG_ERROR("NULL path in unlink\n");
        return DMFSI_ERR_INVALID;
    }
    
    // Device files cannot be deleted through filesystem operations
    DMOD_LOG_ERROR("unlink not supported for device drivers\n");
    return DMFSI_ERR_GENERAL;
}

/**
 * @brief Rename a file
 * @note Not supported for device drivers - devices cannot be renamed through filesystem operations
 */
dmod_dmfsi_dif_api_declaration( 1.0, dmdevfs, int, _rename, (dmfsi_context_t ctx, const char* oldpath, const char* newpath) )
{
    if(dmfsi_dmdevfs_context_is_valid(ctx) == 0)
    {
        DMOD_LOG_ERROR("Invalid context in rename\n");
        return DMFSI_ERR_INVALID;
    }
    
    if(oldpath == NULL || newpath == NULL)
    {
        DMOD_LOG_ERROR("NULL path in rename\n");
        return DMFSI_ERR_INVALID;
    }
    
    // Device files cannot be renamed through filesystem operations
    DMOD_LOG_ERROR("rename not supported for device drivers\n");
    return DMFSI_ERR_GENERAL;
}


// ============================================================================
//                      Local functions
// ============================================================================

/**
 * @brief Configure drivers based on the configuration file
 *
 * Configuration happens in two phases so that ordering can be resolved across
 * the whole config tree instead of just in directory-read order:
 *  1. Walk the config tree and collect every driver configuration into a
 *     pending queue, ordered by `driver_order` (see collect_driver_configs).
 *  2. Actually create the drivers, pulling forward (out of order if needed)
 *     any pending driver that is required (per dmod) by the one being
 *     configured, so a driver is never dmdrvi_create'd before the modules it
 *     depends on have already gone through their own configuration.
 */
static int configure_drivers(dmfsi_context_t ctx, const char* driver_name, const char* config_path)
{
    dmlist_context_t* pending = dmlist_create();
    dmlist_context_t* config_files = dmlist_create();
    if (pending == NULL || config_files == NULL)
    {
        DMOD_LOG_ERROR("Failed to allocate driver configuration queues\n");
        dmlist_destroy(pending);
        dmlist_destroy(config_files);
        return DMFSI_ERR_GENERAL;
    }

    int res = collect_driver_configs(pending, config_files, driver_name, config_path);
    if (res == DMFSI_OK)
    {
        configure_pending_drivers(ctx, pending);
    }

    size_t pending_count = dmlist_size(pending);
    for (size_t i = 0; i < pending_count; i++)
    {
        Dmod_Free(dmlist_get(pending, i));
    }
    dmlist_destroy(pending);

    // Most config files were already freed as their last referencing pending
    // entry finished (see release_config_file_ref()) - this only catches the
    // rare leftover (e.g. a file whose driver never got queued at all).
    size_t config_files_count = dmlist_size(config_files);
    for (size_t i = 0; i < config_files_count; i++)
    {
        config_file_entry_t* file_entry = (config_file_entry_t*)dmlist_get(config_files, i);
        release_config_file(file_entry);
        Dmod_Free(file_entry->path);
        Dmod_Free(file_entry);
    }
    dmlist_destroy(config_files);

    return res;
}

/**
 * @brief Walk the config tree, queuing every driver configuration it finds
 *
 * This mirrors the directory traversal that used to configure drivers
 * immediately, except it only records what needs to be configured. Each
 * discovered file's INI context is wrapped in a ref-counted config_file_entry_t
 * (one reference per pending_driver_t queued from it) so it can be freed via
 * release_config_file_ref() as soon as the last such entry is configured,
 * instead of every file staying alive until the whole tree is done.
 */
static int collect_driver_configs(dmlist_context_t* pending, dmlist_context_t* config_files, const char* driver_name, const char* config_path)
{
    void* dir = Dmod_OpenDir(config_path);
    if (dir == NULL)
    {
        DMOD_LOG_ERROR("Failed to open config directory: %s\n", config_path);
        return DMFSI_ERR_NOT_FOUND;
    }

    const char* entry;
    while ((entry = Dmod_ReadDir(dir)) != NULL)
    {
        if (!strcmp(entry, ".") || !strcmp(entry, "..")) continue;
        // Construct full path for the entry
        char full_path[CONFIG_PATH_LENGTH];
        size_t config_path_len = strlen(config_path);
        size_t entry_len = strlen(entry);

        // Check if we need a separator
        bool needs_separator = (config_path_len > 0 && config_path[config_path_len - 1] != '/');
        size_t required_len = config_path_len + (needs_separator ? 1 : 0) + entry_len + 1;

        if (required_len > CONFIG_PATH_LENGTH)
        {
            DMOD_LOG_ERROR("Path too long: %s/%s\n", config_path, entry);
            continue;
        }

        Dmod_SnPrintf(full_path, sizeof(full_path), "%s%s%s",
                      config_path,
                      needs_separator ? "/" : "",
                      entry);

        if (is_file(full_path))
        {
            char module_name[DMOD_MAX_MODULE_NAME_LENGTH];
            dmini_context_t config_ctx = read_driver_for_config(full_path, module_name, sizeof(module_name), driver_name);
            if (config_ctx == NULL)
            {
                DMOD_LOG_ERROR("Failed to read driver for config: %s\n", full_path);
                continue;
            }

            config_file_entry_t* file_entry = Dmod_Malloc(sizeof(config_file_entry_t));
            if (file_entry == NULL)
            {
                DMOD_LOG_ERROR("Failed to allocate config file entry for: %s\n", full_path);
                dmini_destroy(config_ctx);
                continue;
            }
            file_entry->ctx = config_ctx;
            file_entry->refcount = 0;
            file_entry->path = Dmod_StrDup(full_path);

            if (file_entry->path == NULL || !dmlist_push_back(config_files, file_entry))
            {
                DMOD_LOG_ERROR("Failed to track config context for: %s\n", full_path);
                dmini_destroy(config_ctx);
                Dmod_Free(file_entry->path);
                Dmod_Free(file_entry);
                continue;
            }

            // Section-specific driver_name entries take priority over the file/directory
            // derived driver name. Only queue the main driver when no section-level
            // drivers are present in the file.
            int section_drivers_added = collect_section_driver_configs(pending, file_entry);
            if (section_drivers_added == 0)
            {
                int driver_order = dmini_get_int(config_ctx, INI_MAIN_SECTION, "driver_order", 0);
                if (!add_pending_driver(pending, module_name, file_entry, NULL, driver_order))
                {
                    DMOD_LOG_ERROR("Failed to queue driver configuration: %s\n", module_name);
                }
            }

            // Everything needed to queue the drivers is copied out - the file is
            // parsed again when one of them is configured.
            release_config_file(file_entry);
        }
        else
        {
            // read driver name from directory name
            char module_name[DMOD_MAX_MODULE_NAME_LENGTH];
            read_base_name(entry, module_name, sizeof(module_name));
            if(is_driver(module_name))
            {
                driver_name = module_name;
            }
            int res = collect_driver_configs(pending, config_files, driver_name, full_path);
            if (res != DMFSI_OK)
            {
                DMOD_LOG_ERROR("Failed to configure drivers in directory: %s\n", full_path);
            }
        }
    }
    Dmod_CloseDir(dir);
    return DMFSI_OK;
}

/**
 * @brief Configure a single driver based on its name and configuration file
 */
static driver_node_t* configure_driver(const char* driver_name, dmini_context_t config_ctx, const char* section_name)
{
    DMOD_LOG_STEP_BEGIN("Configuring driver: %s\n", driver_name);
    bool was_loaded = false;
    bool was_enabled = false;
    DMOD_LOG_STEP_PROGRESS(25, "Loading driver module: %s\n", driver_name);
    Dmod_Context_t* driver = prepare_driver_module(driver_name, &was_loaded, &was_enabled);
    if (driver == NULL)
    {
        DMOD_LOG_STEP(1, "Failed to configure driver: %s\n", driver_name);
        return NULL;
    }

    DMOD_LOG_STEP_PROGRESS(50, "Resolving driver interface: %s\n", driver_name);
    dmod_dmdrvi_create_t dmdrvi_create = Dmod_GetDifFunction(driver, dmod_dmdrvi_create_sig);
    if (dmdrvi_create == NULL)
    {
        DMOD_LOG_ERROR("Driver module does not implement dmdrvi_create: %s\n", driver_name);
        cleanup_driver_module(driver_name, was_loaded, was_enabled);
        DMOD_LOG_STEP(1, "Failed to configure driver: %s\n", driver_name);
        return NULL;
    }

    driver_node_t* driver_node = Dmod_Malloc(sizeof(driver_node_t));
    if (driver_node == NULL)
    {
        DMOD_LOG_ERROR("Failed to allocate memory for driver node: %s\n", driver_name);
        cleanup_driver_module(driver_name, was_loaded, was_enabled);
        DMOD_LOG_STEP(1, "Failed to configure driver: %s\n", driver_name);
        return NULL;
    }

    DMOD_LOG_STEP_PROGRESS(75, "Creating driver context: %s\n", driver_name);
    driver_node->was_loaded = was_loaded;
    driver_node->was_enabled = was_enabled;
    driver_node->is_dynamic = false;
    driver_node->is_builtin = false;
    driver_node->is_devkey = false;
    driver_node->secret_size = 0;
    driver_node->is_partition = false;
    driver_node->part_offset = 0;
    driver_node->part_length = 0;
    driver_node->parent_path = NULL;
    driver_node->friends_group = NULL;
    driver_node->friend_role = NULL;
    driver_node->report_mask = read_report_mask(config_ctx, section_name, driver_name);
    driver_node->reported = 0;
    driver_node->open_count = 0;
    driver_node->removed = false;
    driver_node->config_dir = NULL;
    driver_node->free_context_on_release = false;
    driver_node->context_owner = NULL;
    driver_node->driver = driver;
    driver_node->driver_context = dmdrvi_create(config_ctx, &driver_node->dev_num);
    if (driver_node->driver_context == NULL)
    {
        DMOD_LOG_ERROR("Failed to create driver context: %s\n", driver_name);
        cleanup_driver_module(driver_name, was_loaded, was_enabled);
        Dmod_Free(driver_node);
        DMOD_LOG_STEP(1, "Failed to configure driver: %s\n", driver_name);
        return NULL;
    }

    /*
     * dmini strings belong to config_ctx, which is released as soon as the
     * last pending entry from the file has been configured.  Friends metadata
     * has to live for the whole device lifetime, so retain our own copies.
     * Section-based configurations are active here and therefore use NULL;
     * traditional single-driver files normally keep these keys in [main].
     */
    const char* friends_group = section_name != NULL
        ? dmini_get_string(config_ctx, NULL, "friends_group", NULL)
        : dmini_get_string(config_ctx, INI_MAIN_SECTION, "friends_group",
              dmini_get_string(config_ctx, NULL, "friends_group", NULL));
    const char* friend_role = section_name != NULL
        ? dmini_get_string(config_ctx, NULL, "friend_role", NULL)
        : dmini_get_string(config_ctx, INI_MAIN_SECTION, "friend_role",
              dmini_get_string(config_ctx, NULL, "friend_role", NULL));

    if (friends_group != NULL && friends_group[0] != '\0')
    {
        driver_node->friends_group = Dmod_StrDup(friends_group);
        if (driver_node->friends_group == NULL)
        {
            DMOD_LOG_ERROR("Failed to retain friends group for driver: %s\n", driver_name);
            dmod_dmdrvi_free_t dmdrvi_free = Dmod_GetDifFunction(driver, dmod_dmdrvi_free_sig);
            if (dmdrvi_free != NULL)
            {
                dmdrvi_free(driver_node->driver_context);
            }
            cleanup_driver_module(driver_name, was_loaded, was_enabled);
            Dmod_Free(driver_node);
            DMOD_LOG_STEP(1, "Failed to configure driver: %s\n", driver_name);
            return NULL;
        }
    }
    if (friend_role != NULL && friend_role[0] != '\0')
    {
        driver_node->friend_role = Dmod_StrDup(friend_role);
        if (driver_node->friend_role == NULL)
        {
            DMOD_LOG_ERROR("Failed to retain friend role for driver: %s\n", driver_name);
            dmod_dmdrvi_free_t dmdrvi_free = Dmod_GetDifFunction(driver, dmod_dmdrvi_free_sig);
            if (dmdrvi_free != NULL)
            {
                dmdrvi_free(driver_node->driver_context);
            }
            cleanup_driver_module(driver_name, was_loaded, was_enabled);
            Dmod_Free(driver_node->friends_group);
            Dmod_Free(driver_node);
            DMOD_LOG_STEP(1, "Failed to configure driver: %s\n", driver_name);
            return NULL;
        }
    }

    if ((driver_node->dev_num.flags & DMDRVI_NUM_ALT_NAME) != 0 && driver_node->dev_num.alt_name[0] == '\0')
    {
        if (section_name != NULL && section_name[0] != '\0' && strcmp(section_name, driver_name) != 0)
        {
            Dmod_SnPrintf(driver_node->dev_num.alt_name, sizeof(driver_node->dev_num.alt_name), "%s", section_name);
        }
        else
        {
            driver_node->dev_num.flags &= ~DMDRVI_NUM_ALT_NAME;
        }
    }

    DMOD_LOG_STEP_PROGRESS(90, "Reading driver node path: %s\n", driver_name);
    if(read_driver_node_path( driver_node, driver_node->path, sizeof(driver_node->path) ) != 0)
    {
        DMOD_LOG_ERROR("Failed to read driver node path: %s\n", driver_name);
        dmod_dmdrvi_free_t dmdrvi_free = Dmod_GetDifFunction(driver, dmod_dmdrvi_free_sig);
        if (dmdrvi_free != NULL)
        {
            dmdrvi_free(driver_node->driver_context);
        }
        cleanup_driver_module(driver_name, was_loaded, was_enabled);
        free_driver_node(driver_node);
        DMOD_LOG_STEP(1, "Failed to configure driver: %s\n", driver_name);
        return NULL;
    }

    DMOD_LOG_STEP(0, "Configured driver: %s (path: %s)\n", driver_name, driver_node->path);

    return driver_node;
}

/**
 * @brief Queue drivers for non-main sections that contain a driver_name key
 *
 * Iterates over all sections in the dmini context using dmini_section_count
 * and dmini_section_name. For each non-main section that contains a driver_name
 * key, a pending entry is queued that remembers the section name so the INI
 * context can be restricted to it (via dmini_set_active_section) at the point
 * it is actually configured.
 *
 * Returns the number of section-specific drivers that were successfully queued.
 * A non-zero return value signals to the caller that the file is a multi-driver
 * config and no fallback main driver should be queued.
 */
static int collect_section_driver_configs(dmlist_context_t* pending, config_file_entry_t* file_entry)
{
    int num_added = 0;
    dmini_context_t config_ctx = file_entry->ctx;
    int section_count = dmini_section_count(config_ctx);

    for (int i = 0; i < section_count; i++)
    {
        const char* section_name = dmini_section_name(config_ctx, i);

        // Skip the global (unnamed) section and the [main] section
        if (section_name == NULL || strcmp(section_name, INI_MAIN_SECTION) == 0) continue;

        // Only process sections that declare a driver_name
        if (!dmini_has_key(config_ctx, section_name, "driver_name")) continue;

        const char* drv_name = dmini_get_string(config_ctx, section_name, "driver_name", NULL);
        if (drv_name == NULL) continue;

        int driver_order = dmini_get_int(config_ctx, section_name, "driver_order", 0);

        if (add_pending_driver(pending, drv_name, file_entry, section_name, driver_order))
        {
            num_added++;
        }
        else
        {
            DMOD_LOG_ERROR("Failed to queue driver configuration for section [%s]: %s\n",
                           section_name, drv_name);
        }
    }

    return num_added;
}

/**
 * @brief Queue a driver configuration, inserted in `driver_order` position
 *
 * Entries are kept sorted by ascending driver_order (default 0), using a
 * stable insertion so entries that share the same driver_order stay in the
 * order they were discovered while walking the config tree.
 */
static bool add_pending_driver(dmlist_context_t* pending, const char* module_name, config_file_entry_t* file_entry, const char* section_name, int driver_order)
{
    pending_driver_t* new_entry = Dmod_Malloc(sizeof(pending_driver_t));
    if (new_entry == NULL)
    {
        DMOD_LOG_ERROR("Failed to allocate pending driver entry: %s\n", module_name);
        return false;
    }

    memset(new_entry, 0, sizeof(*new_entry));
    strncpy(new_entry->module_name, module_name, sizeof(new_entry->module_name));
    new_entry->module_name[sizeof(new_entry->module_name) - 1] = '\0';
    new_entry->file_entry = file_entry;
    new_entry->driver_order = driver_order;
    if (section_name != NULL)
    {
        new_entry->has_section = true;
        strncpy(new_entry->section_name, section_name, sizeof(new_entry->section_name));
        new_entry->section_name[sizeof(new_entry->section_name) - 1] = '\0';
    }

    size_t count = dmlist_size(pending);
    size_t insert_pos = count;
    for (size_t i = 0; i < count; i++)
    {
        pending_driver_t* existing = (pending_driver_t*)dmlist_get(pending, i);
        if (existing->driver_order > driver_order)
        {
            insert_pos = i;
            break;
        }
    }

    if (!dmlist_insert(pending, insert_pos, new_entry))
    {
        Dmod_Free(new_entry);
        return false;
    }

    file_entry->refcount++;
    return true;
}

/**
 * @brief Drop this pending entry's reference to its config file, freeing the
 *        underlying dmini_context_t once the last entry sharing it is done
 *        (see config_file_entry_t), instead of waiting for the whole
 *        /configs walk to finish.
 */
static void release_config_file_ref(config_file_entry_t* file_entry)
{
    if (file_entry == NULL) return;

    file_entry->refcount--;
    if (file_entry->refcount <= 0)
    {
        release_config_file(file_entry);
    }
}

/**
 * @brief Parse a queued config file (again) for configuring one of its drivers
 *
 * Any other file still parsed for an earlier driver is released first, so at
 * most one file is parsed at a time; the same file stays parsed for its
 * following drivers instead of being parsed once per driver.
 *
 * @return The parsed INI, owned by file_entry, or NULL if the file cannot be
 *         parsed.
 */
static dmini_context_t acquire_config_file(dmlist_context_t* pending, config_file_entry_t* file_entry)
{
    size_t count = dmlist_size(pending);
    for (size_t i = 0; i < count; i++)
    {
        pending_driver_t* other = (pending_driver_t*)dmlist_get(pending, i);
        if (other->file_entry != file_entry)
        {
            release_config_file(other->file_entry);
        }
    }

    if (file_entry->ctx != NULL)
    {
        return file_entry->ctx;
    }

    file_entry->ctx = dmini_create();
    if (file_entry->ctx == NULL)
    {
        DMOD_LOG_ERROR("Failed to create INI context\n");
        return NULL;
    }
    if (dmini_parse_file(file_entry->ctx, file_entry->path) != DMINI_OK)
    {
        DMOD_LOG_ERROR("Failed to parse INI file: %s\n", file_entry->path);
        release_config_file(file_entry);
        return NULL;
    }
    return file_entry->ctx;
}

/**
 * @brief Free the parsed INI of a config file - it is parsed again if another
 *        of its drivers still needs it (see config_file_entry_t)
 */
static void release_config_file(config_file_entry_t* file_entry)
{
    if (file_entry != NULL && file_entry->ctx != NULL)
    {
        dmini_destroy(file_entry->ctx);
        file_entry->ctx = NULL;
    }
}

/**
 * @brief Configure every queued driver, respecting driver_order and dependencies
 */
static int configure_pending_drivers(dmfsi_context_t ctx, dmlist_context_t* pending)
{
    size_t count = dmlist_size(pending);
    for (size_t i = 0; i < count; i++)
    {
        pending_driver_t* entry = (pending_driver_t*)dmlist_get(pending, i);
        if (!entry->configured)
        {
            configure_pending_entry(ctx, pending, entry);
        }
    }
    return DMFSI_OK;
}

/**
 * @brief Configure a single queued driver, first configuring any of its
 *        still-pending required modules
 *
 * dmod already guarantees required modules are loaded and enabled before a
 * driver is loaded, but that is not enough: a required module may not have
 * gone through its own dmdrvi_create yet, so it can still be functionally
 * unconfigured (e.g. a clock not yet set up) when a dependent driver tries to
 * use it during its own configuration. Resolving dependencies here, ahead of
 * driver_order, ensures a driver's prerequisites are always configured first.
 */
static bool configure_pending_entry(dmfsi_context_t ctx, dmlist_context_t* pending, pending_driver_t* entry)
{
    if (entry->configured)
    {
        return true;
    }
    if (entry->configuring)
    {
        DMOD_LOG_ERROR("Circular driver dependency detected while configuring: %s\n", entry->module_name);
        return false;
    }

    entry->configuring = true;
    bool deps_ok = configure_required_dependencies(ctx, pending, entry);
    entry->configuring = false;

    if (!deps_ok)
    {
        DMOD_LOG_ERROR("Failed to configure driver: %s\n", entry->module_name);
        release_config_file_ref(entry->file_entry);
        return false;
    }

    // Restrict the INI context to this entry's section (if any) so the driver
    // only sees its own keys, mirroring what the immediate-configuration code
    // used to do around each dmdrvi_create call. Without this, section == NULL
    // lookups inside the driver resolve to the empty global section instead of
    // the intended one, silently handing the driver only default values.
    // Parsed only now, after the dependencies above (which may have parsed
    // other files) - see config_file_entry_t.
    dmini_context_t config_ctx = acquire_config_file(pending, entry->file_entry);
    if (config_ctx == NULL)
    {
        DMOD_LOG_ERROR("Failed to configure driver: %s\n", entry->module_name);
        release_config_file_ref(entry->file_entry);
        return false;
    }

    driver_node_t* driver_node;
    if (entry->has_section)
    {
        dmini_set_active_section(config_ctx, entry->section_name, 0);
        driver_node = configure_driver(entry->module_name, config_ctx, entry->section_name);
        dmini_clear_active_section(config_ctx, 0);
    }
    else
    {
        driver_node = configure_driver(entry->module_name, config_ctx, NULL);
    }

    if (driver_node == NULL)
    {
        DMOD_LOG_ERROR("Failed to configure driver: %s\n", entry->module_name);
        release_config_file_ref(entry->file_entry);
        return false;
    }

    // Under the lock: a configuration directory is loaded while the mount is in
    // use (fopen() looks nodes up, the hot-plug worker adds and removes them).
    dmosi_mutex_lock(g_devfs_mutex);
    bool added = dmlist_push_back(ctx->drivers, driver_node);
    dmosi_mutex_unlock(g_devfs_mutex);
    if (!added)
    {
        DMOD_LOG_ERROR("Failed to add driver to list: %s\n", entry->module_name);
        free_driver_node(driver_node);
        release_config_file_ref(entry->file_entry);
        return false;
    }

    // Only true if this driver is configured into an already-mounted
    // instance rather than during the initial _init() (e.g. a future
    // runtime-added configuration) - dmfsi_dmdevfs_mounted() handles the
    // initial batch once the mount itself becomes ready.
    dmosi_mutex_lock(g_devfs_mutex);
    bool ready = ctx->ready;
    path_t mount_path;
    if (ready)
    {
        strncpy(mount_path, ctx->mount_path, sizeof(mount_path));
        mount_path[sizeof(mount_path) - 1] = '\0';
    }
    dmosi_mutex_unlock(g_devfs_mutex);
    if (ready)
    {
        notify_driver_path_ready(mount_path, driver_node);
        notify_friends_about_node(ctx, driver_node, dmdrvi_dev_state_ready);
        notify_node_about_friends(ctx, driver_node);
        report_node_ready(mount_path, driver_node);
        scan_partitions(ctx, mount_path, driver_node);
    }

    entry->configured = true;
    release_config_file_ref(entry->file_entry);
    return true;
}

/**
 * @brief Make sure every module required (per dmod) by `entry` is already configured
 *
 * Dependencies are read via Dmod_IsModuleRequired() against dmod's live module
 * registry rather than via Dmod_FindModuleFile()/Dmod_ReadRequiredModules() on
 * a module file. The file-based APIs only work when each module exists as a
 * standalone .dmf/.dmfc on a search path; on targets where all modules are
 * bundled into a single embedded package (e.g. modules.dmp baked into ROM),
 * no individual file can ever be found, silently turning dependency detection
 * into a no-op. Dmod_IsModuleRequired() instead inspects the module's context
 * once it is loaded (from a file or from a package alike), so it works in
 * both deployment styles.
 */
static bool configure_required_dependencies(dmfsi_context_t ctx, dmlist_context_t* pending, pending_driver_t* entry)
{
    // Load (without enabling/configuring) so dmod records entry's required
    // modules; prepare_driver_module() will see it as already loaded shortly
    // after and skip straight to enabling it.
    if (Dmod_LoadModuleByName(entry->module_name) == NULL)
    {
        // Let configure_driver() surface and log the real load failure.
        return true;
    }

    size_t count = dmlist_size(pending);
    for (size_t i = 0; i < count; i++)
    {
        pending_driver_t* candidate = (pending_driver_t*)dmlist_get(pending, i);
        if (candidate == entry || candidate->configured)
        {
            continue;
        }

        if (!Dmod_IsModuleRequired(entry->module_name, candidate->module_name))
        {
            continue;
        }

        if (!configure_pending_entry(ctx, pending, candidate))
        {
            DMOD_LOG_ERROR("Failed to configure required driver '%s' needed by '%s'\n",
                           candidate->module_name, entry->module_name);
            return false;
        }
    }

    return true;
}

/**
 * @brief Unconfigure and unload all drivers
 */
static int unconfigure_drivers(dmfsi_context_t ctx)
{
    if (ctx == NULL || ctx->drivers == NULL)
    {
        return DMFSI_ERR_INVALID;
    }

    size_t list_size = dmlist_size(ctx->drivers);
    for (size_t i = list_size; i-- > 0;)
    {
        driver_node_t* driver_node = (driver_node_t*)dmlist_get(ctx->drivers, i);
        if (driver_node != NULL)
        {
            // Before the driver goes away: stops the services started for it,
            // which may still talk to the device while they shut down.
            report_node_removed(driver_node);

            // Dynamic (hot-plugged) nodes share driver_context/driver with the node that
            // owns them (created via dmdrvi_create) - only the owner may free the context
            // or release the module, otherwise it would be freed/unloaded more than once.
            // Built-in nodes never had a module to begin with.
            if (!driver_node->is_dynamic && !driver_node->is_builtin && !driver_node->is_partition)
            {
                dmod_dmdrvi_free_t dmdrvi_free = Dmod_GetDifFunction(driver_node->driver, dmod_dmdrvi_free_sig);
                if (dmdrvi_free != NULL)
                {
                    dmdrvi_free(driver_node->driver_context);
                    DMOD_LOG_INFO("Freed driver context for: %s\n", Dmod_GetName(driver_node->driver));
                }
                cleanup_driver_module(Dmod_GetName(driver_node->driver), driver_node->was_loaded, driver_node->was_enabled);
            }
            free_driver_node(driver_node);
        }
    }

    dmlist_clear(ctx->drivers);

    DMOD_LOG_INFO("Unconfigured all drivers\n");

    return DMFSI_OK;
}

/**
 * @brief Create the built-in "null" device node, exposed at the root of
 *        every mount (see DMDEVFS_NULL_DEVICE_NAME)
 *
 * Unlike configure_driver(), this does not load a dmdrvi module: is_builtin
 * is set instead, and every place that would otherwise call into the
 * driver module (fopen/fread/fwrite/ioctl/flush/stat/...) special-cases it.
 */
static driver_node_t* create_builtin_null_device(void)
{
    driver_node_t* node = Dmod_Malloc(sizeof(driver_node_t));
    if (node == NULL)
    {
        DMOD_LOG_ERROR("Failed to allocate memory for built-in null device\n");
        return NULL;
    }

    memset(node, 0, sizeof(*node));
    node->is_builtin = true;
    Dmod_SnPrintf(node->path, sizeof(node->path), "/%s", DMDEVFS_NULL_DEVICE_NAME);
    return node;
}

/**
 * @brief Create the node the root of a mount opens (see dmfsi_context::control)
 *
 * Like the null device it has no driver module (is_builtin): reads report EOF,
 * writes are discarded, and the only thing it does is answer the DMDEVFS_IOCTL_*
 * commands (control_ioctl()).
 */
static driver_node_t* create_builtin_control_node(void)
{
    driver_node_t* node = Dmod_Malloc(sizeof(driver_node_t));
    if (node == NULL)
    {
        DMOD_LOG_ERROR("Failed to allocate memory for the control node\n");
        return NULL;
    }

    memset(node, 0, sizeof(*node));
    node->is_builtin = true;
    Dmod_SnPrintf(node->path, sizeof(node->path), "%s", ROOT_DIRECTORY_NAME);
    return node;
}

/**
 * @brief Take a reference on the control node of a mount, as find_and_ref_driver_node() does on a driver node
 *
 * @return The node, or NULL when it could not be created at mount time
 */
static driver_node_t* ref_control_node( dmfsi_context_t ctx )
{
    dmosi_mutex_lock(g_devfs_mutex);
    driver_node_t* node = ctx->control;
    if (node != NULL)
    {
        node->open_count++;
    }
    dmosi_mutex_unlock(g_devfs_mutex);
    return node;
}

/**
 * @brief Carry out a DMDEVFS_IOCTL_* command on a mount
 */
static int control_ioctl( dmfsi_context_t ctx, int request, void* arg )
{
    switch (request)
    {
        case DMDEVFS_IOCTL_ADD_CONFIG_DIR:
            return queue_config_dir_event(ctx, (const char*)arg, true);
        case DMDEVFS_IOCTL_REMOVE_CONFIG_DIR:
            return queue_config_dir_event(ctx, (const char*)arg, false);
        default:
            return DMFSI_ERR_NOT_FOUND;
    }
}

/**
 * @brief Create the built-in device secret node (see DMDEVFS_DEVKEY_DEVICE_NAME)
 *        from the secret given in the mount's configuration string
 */
static driver_node_t* create_builtin_devkey_device(const char* secret, size_t size)
{
    driver_node_t* node = Dmod_Malloc(sizeof(driver_node_t));
    if (node == NULL)
    {
        DMOD_LOG_ERROR("Failed to allocate memory for the device secret node\n");
        return NULL;
    }

    memset(node, 0, sizeof(*node));
    node->is_builtin = true;
    node->is_devkey = true;
    node->secret_size = size;
    memcpy(node->secret, secret, size);
    Dmod_SnPrintf(node->path, sizeof(node->path), "/%s", DMDEVFS_DEVKEY_DEVICE_NAME);
    return node;
}

/**
 * @brief Check if a path is a file
 */
static bool is_file(const char* path)
{
    // Check if path exists
    if (Dmod_Access(path, DMOD_F_OK) != 0)
    {
        return false;
    }
    
    // Try to open as directory - if it succeeds, it's a directory, not a file
    void* dir_handle = Dmod_OpenDir(path);
    if (dir_handle != NULL)
    {
        Dmod_CloseDir(dir_handle);
        return false;  // It's a directory
    }
    
    return true;  // It's a file
}

/**
 * @brief Check if a path is a directory
 */
static bool is_driver( const char* name)
{
    char module_name[DMOD_MAX_MODULE_NAME_LENGTH] = {0};
    return Dmod_FindMatch(name, module_name, sizeof(module_name));
}

/**
 * @brief Extract base name from a path
 */
static void read_base_name(const char* path, char* base_name, size_t name_size)
{
    const char* last_slash = strrchr(path, '/');
    const char* name_start = (last_slash != NULL) ? last_slash + 1 : path;
    strncpy(base_name, name_start, name_size);
    base_name[name_size - 1] = '\0';
}

/**
 * @brief Extract directory name from a path, handling trailing slashes
 * @param path Path to extract directory name from (may have trailing slash)
 * @param dir_name Output buffer for directory name
 * @param name_size Size of output buffer
 * 
 * Examples:
 * - "dev/" -> "dev"
 * - "/dev/" -> "dev"
 * - "dmspiflash0/" -> "dmspiflash0"
 * - "/" -> "" (root has no name)
 */
static void read_dir_name_from_path(const char* path, char* dir_name, size_t name_size)
{
    if (path == NULL || dir_name == NULL || name_size == 0)
    {
        if (dir_name && name_size > 0)
        {
            dir_name[0] = '\0';
        }
        return;
    }

    // Find the length without trailing slashes
    size_t len = strlen(path);
    while (len > 1 && path[len - 1] == '/')
    {
        len--;
    }

    // Special case: if path is just "/", return empty
    if (len == 1 && path[0] == '/')
    {
        dir_name[0] = '\0';
        return;
    }

    // Find the last slash before the directory name
    const char* last_slash = NULL;
    for (size_t i = 0; i < len; i++)
    {
        if (path[i] == '/')
        {
            last_slash = &path[i];
        }
    }

    // Extract the directory name
    const char* name_start = (last_slash != NULL) ? last_slash + 1 : path;
    size_t name_len = len - (name_start - path);
    
    // Use snprintf for safe copying with guaranteed null-termination
    int written = Dmod_SnPrintf(dir_name, name_size, "%.*s", (int)name_len, name_start);
    if (written < 0 || (size_t)written >= name_size)
    {
        // Truncated, but snprintf ensures null-termination
        dir_name[name_size - 1] = '\0';
    }
}

/**
 * @brief Extract the first path component of full_path that comes after base_path
 * @param base_path The directory currently being listed (e.g., "/" or "/foo")
 * @param full_path The driver's parent directory path (e.g., "/foo/bar/")
 * @param dir_name  Output buffer for the immediate subdirectory name
 * @param name_size Size of the output buffer
 *
 * Examples:
 * - base="/",       full="/dmgpio8/"   -> "dmgpio8"
 * - base="/",       full="/a/b/c/"     -> "a"
 * - base="/a",      full="/a/b/c/"     -> "b"
 * - base="/a/b",    full="/a/b/c/"     -> "c"
 */
static void read_next_subdir_name(const char* base_path, const char* full_path, char* dir_name, size_t name_size)
{
    if (base_path == NULL || full_path == NULL || dir_name == NULL || name_size == 0)
    {
        if (dir_name && name_size > 0)
        {
            dir_name[0] = '\0';
        }
        return;
    }

    // Compute effective length of base_path without trailing slashes
    size_t base_len = strlen(base_path);
    while (base_len > 1 && base_path[base_len - 1] == '/')
    {
        base_len--;
    }

    const char* start;
    if (base_len == 1 && base_path[0] == '/')
    {
        // Base is the root directory; skip the leading '/' in full_path if present
        start = (full_path[0] == '/') ? full_path + 1 : full_path;
    }
    else
    {
        // Skip past the base_path prefix and the separator '/'
        if (strncmp(full_path, base_path, base_len) == 0 && full_path[base_len] == '/')
        {
            start = full_path + base_len + 1;
        }
        else
        {
            // Fallback: return the first component of full_path
            start = full_path;
        }
    }

    // Copy up to the next '/' (or end of string)
    const char* end = start;
    while (*end != '\0' && *end != '/')
    {
        end++;
    }

    size_t len = (size_t)(end - start);
    if (len >= name_size)
    {
        len = name_size - 1;
    }
    strncpy(dir_name, start, len);
    dir_name[len] = '\0';
}

/**
 * @brief Read driver name from configuration file
 */
static dmini_context_t read_driver_for_config(const char* config_path, char* driver_name, size_t name_size, const char* default_driver)
{
    dmini_context_t ctx = dmini_create();
    if (ctx == NULL)
    {
        DMOD_LOG_ERROR("Failed to create INI context\n");
        return NULL;
    }

    int res = dmini_parse_file(ctx, config_path);
    if (res != DMINI_OK)
    {
        DMOD_LOG_ERROR("Failed to parse INI file: %s\n", config_path);
        dmini_destroy(ctx);
        return NULL;  
    }

    const char* name = dmini_get_string(ctx, "main", "driver_name", default_driver);
    if(name != NULL)
    {
        strncpy(driver_name, name, name_size);
        driver_name[name_size - 1] = '\0';
        return ctx;
    }
    
    read_base_name(config_path, driver_name, name_size);

    // cut the `.ini` extension if present
    char* ext = strrchr(driver_name, '.');
    if (ext != NULL && strcmp(ext, ".ini") == 0)
    {
        *ext = '\0';
    }
    return ctx;
}

/**
 * @brief Prepare and load a driver module
 */
static Dmod_Context_t* prepare_driver_module(const char* driver_name, bool* was_loaded, bool* was_enabled)
{
    *was_loaded = Dmod_IsModuleLoaded(driver_name);
    *was_enabled = Dmod_IsModuleEnabled(driver_name);
    Dmod_Context_t* driver = Dmod_LoadModuleByName(driver_name);
    if (driver == NULL)
    {
        DMOD_LOG_ERROR("Failed to load driver module: %s\n", driver_name);
        return NULL;
    }
    if (!*was_enabled && !Dmod_EnableModule(driver_name, true, NULL))
    {
        DMOD_LOG_ERROR("Failed to enable driver module: %s\n", driver_name);
        if(!*was_loaded)
        {
            Dmod_UnloadModule(driver_name, false);
        }
        return NULL;
    }

    DMOD_LOG_INFO("Prepared driver module: %s (was_loaded: %d, was_enabled: %d)\n", driver_name, *was_loaded, *was_enabled);
    return driver;
}

/**
 * @brief Cleanup and unload a driver module
 */
static void cleanup_driver_module(const char* driver_name, bool was_loaded, bool was_enabled)
{
    if(!was_enabled)
    {
        Dmod_DisableModule(driver_name, false);
    }
    if(!was_loaded)
    {
        Dmod_UnloadModule(driver_name, false);
    }
}

/**
 * @brief Read the path associated with a driver directory
 */
static int read_driver_parent_directory( const driver_node_t* node, char* path_buffer, size_t buffer_size )
{
    if (node == NULL || path_buffer == NULL || buffer_size == 0)
    {
        return DMFSI_ERR_INVALID;
    }

    memset(path_buffer, 0, buffer_size);

    if(node->is_builtin)
    {
        // Built-in devices (e.g. "null") always live at the mount's root
        strncpy(path_buffer, ROOT_DIRECTORY_NAME, buffer_size);
        return DMFSI_OK;
    }

    const char* driver_name = Dmod_GetName( node->driver );
    if(driver_name == NULL)
    {
        return DMFSI_ERR_NOT_FOUND;
    }
    bool major_given = (node->dev_num.flags & DMDRVI_NUM_MAJOR) != 0;
    bool minor_given = (node->dev_num.flags & DMDRVI_NUM_MINOR) != 0;
    if(major_given && minor_given)
    {
        Dmod_SnPrintf(path_buffer, buffer_size, "/%s%u/", driver_name, node->dev_num.major);
    }
    else if(minor_given)
    {
        Dmod_SnPrintf(path_buffer, buffer_size, "/%sx/", driver_name);
    }
    else 
    {
        strncpy(path_buffer, ROOT_DIRECTORY_NAME, buffer_size);
    }
    return DMFSI_OK;
}

/**
 * @brief Read the path associated with a driver node
 */
static int read_driver_node_path( const driver_node_t* node, char* path_buffer, size_t buffer_size )
{
    if (node == NULL || path_buffer == NULL || buffer_size == 0)
    {
        return DMFSI_ERR_INVALID;
    }
    memset(path_buffer, 0, buffer_size);    

    if(read_driver_parent_directory( node, path_buffer, buffer_size ) != DMFSI_OK)
    {
        return DMFSI_ERR_GENERAL;
    }
    bool major_given = (node->dev_num.flags & DMDRVI_NUM_MAJOR) != 0;
    bool minor_given = (node->dev_num.flags & DMDRVI_NUM_MINOR) != 0;
    bool name_given = (node->dev_num.flags & DMDRVI_NUM_ALT_NAME) != 0 && node->dev_num.alt_name[0] != '\0';
    size_t current_length = strlen(path_buffer);
    if(current_length >= buffer_size)
    {
        DMOD_LOG_ERROR("Buffer too small for driver path\n");
        return DMFSI_ERR_NO_SPACE;
    }
    path_buffer += current_length;
    buffer_size -= current_length;
    if(name_given)
    {
        Dmod_SnPrintf(path_buffer, buffer_size, "%s", node->dev_num.alt_name);
    }
    else if(minor_given)
    {
        Dmod_SnPrintf(path_buffer, buffer_size, "%u", node->dev_num.minor);
    }
    else 
    {
        const char* driver_name = Dmod_GetName( node->driver );
        if(driver_name == NULL)
        {
            return DMFSI_ERR_NOT_FOUND;
        }
        if(major_given)
        {
            Dmod_SnPrintf(path_buffer, buffer_size, "%s%u", driver_name, node->dev_num.major);
        }
        else 
        {
            strncpy(path_buffer, driver_name, buffer_size);
        }
    }
    return DMFSI_OK;
}

/**
 * @brief Compare two paths, ignoring trailing slashes
 * @param path1 First path to compare
 * @param path2 Second path to compare  
 * @return 0 if equal, non-zero if different
 * 
 * Note: The root path "/" is treated specially and retains its slash.
 * For example, "/" and "//" are considered equal, but "dir" and "dir/" are also equal.
 */
static int compare_paths_ignore_trailing_slash( const char* path1, const char* path2 )
{
    // Handle NULL pointers - both NULL is equal, one NULL is different
    if (path1 == NULL && path2 == NULL)
    {
        return 0;
    }
    if (path1 == NULL || path2 == NULL)
    {
        return 1;
    }

    // Get lengths
    size_t len1 = strlen(path1);
    size_t len2 = strlen(path2);
    
    // Remove trailing slashes from both paths for comparison
    // Keep at least "/" if that's the entire path (len > 1 ensures we keep root "/")
    while (len1 > 1 && path1[len1 - 1] == '/')
    {
        len1--;
    }
    while (len2 > 1 && path2[len2 - 1] == '/')
    {
        len2--;
    }
    
    // Lengths must match
    if (len1 != len2)
    {
        return 1;
    }
    
    // Content must match
    return strncmp(path1, path2, len1);
}

/**
 * @brief Compare the path of a driver directory with a given path
 * 
 * This function checks whether a driver node is reachable from the given path,
 * either directly (its parent directory exactly matches path) or indirectly
 * (its parent directory is a subdirectory of path).
 * 
 * @param data Pointer to driver_node_t
 * @param user_data Pointer to directory path string
 * @return 0 if the node is reachable from the given path, non-zero otherwise
 * 
 * Example: When listing directory "/", this function returns 0 for any driver
 * node, including those with parent "dmspiflash0/" or deeper paths.
 * When listing "dmspiflash0", it returns 0 for nodes whose parent starts with
 * "dmspiflash0/", enabling both direct files and nested subdirectories.
 * 
 * Note: Trailing slashes are ignored in comparison.
 */
static int compare_driver_directory( const void* data, const void* user_data )
{
    const driver_node_t* node = (const driver_node_t*)data;
    const char* path = (const char*)user_data;
    if (node == NULL || path == NULL)
    {
        return 0;
    }

    char parent_dir[MAX_PATH_LENGTH] = {0};
    if(read_driver_parent_directory(node, parent_dir, sizeof(parent_dir)) != 0)
    {
        return -1;
    }

    // Check for exact match (driver is directly in this directory)
    if (compare_paths_ignore_trailing_slash(path, parent_dir) == 0)
    {
        return 0;
    }

    // Check if the driver is in a subdirectory of path.
    // Determine the effective length of path without trailing slashes.
    size_t path_len = strlen(path);
    while (path_len > 1 && path[path_len - 1] == '/')
    {
        path_len--;
    }

    // Root directory "/" is an ancestor of every path
    if (path_len == 1 && path[0] == '/')
    {
        return 0;
    }

    // parent_dir must start with path followed by '/' to be a subdirectory
    if (strncmp(parent_dir, path, path_len) == 0 && parent_dir[path_len] == '/')
    {
        return 0;
    }

    return 1;
}

/**
 * @brief Compare the path of a driver node with a given path
 */
static int compare_driver_node_path( const void* data, const void* user_data )
{
    const driver_node_t* node = (const driver_node_t*)data;
    const char* path = (const char*)user_data;
    if (node == NULL || path == NULL)
    {
        return 0;
    }

    return strcmp(node->path, path);
}

/**
 * @brief Compare a driver node with a given driver node
 */
static int compare_driver(const void* data, const void* user_data )
{
    const driver_node_t* node = (const driver_node_t*)data;
    const driver_node_t* target = (const driver_node_t*)user_data;
    if (node == NULL || target == NULL)
    {
        return -1;
    }

    return (node == target) ? 0 : -1;
}

/**
 * @brief Check if a path is a directory
 *
 * Locked: ctx->drivers may be concurrently mutated by the hot-plug worker
 * thread (see dmdrvi_device_available()/_unavailable()).
 */
static bool is_directory( dmfsi_context_t ctx, const char* path )
{
    if (strcmp(path, ROOT_DIRECTORY_NAME) == 0)
    {
        return true;
    }
    dmosi_mutex_lock(g_devfs_mutex);
    bool found = dmlist_find(ctx->drivers, path, compare_driver_directory) != NULL;
    dmosi_mutex_unlock(g_devfs_mutex);
    return found;
}

/**
 * @brief Get the next driver node in a directory
 *
 * Locked: see is_directory().
 */
static driver_node_t* get_next_driver_node( dmfsi_context_t ctx, driver_node_t* current, const char* path )
{
    dmosi_mutex_lock(g_devfs_mutex);
    driver_node_t* next = (driver_node_t*)dmlist_find_next(ctx->drivers, current, path, compare_driver_directory);
    dmosi_mutex_unlock(g_devfs_mutex);
    return next;
}

/**
 * @brief Find a driver node by its path
 *
 * Locked: see is_directory().
 */
static driver_node_t* find_driver_node( dmfsi_context_t ctx, const char* path )
{
    dmosi_mutex_lock(g_devfs_mutex);
    driver_node_t* node = (driver_node_t*)dmlist_find(ctx->drivers, path, compare_driver_node_path);
    dmosi_mutex_unlock(g_devfs_mutex);
    return node;
}

/**
 * @brief Look up a driver node and take a reference on it, atomically
 *
 * Used by _fopen() instead of the plain find_driver_node() above: a file
 * handle keeps its driver_node_t* for the handle's whole lifetime (see
 * file_handle_t::driver), so between finding the node and actually starting
 * to hold that reference there must be no window where
 * process_device_unavailable() (running on the hot-plug thread, under this
 * same g_devfs_mutex) can free it out from under the about-to-be-created
 * handle. See release_driver_node_ref() for the other half.
 *
 * @return The node with its open_count already incremented, or NULL if no
 *         node matches path.
 */
static driver_node_t* find_and_ref_driver_node( dmfsi_context_t ctx, const char* path )
{
    dmosi_mutex_lock(g_devfs_mutex);
    driver_node_t* node = (driver_node_t*)dmlist_find(ctx->drivers, path, compare_driver_node_path);
    if (node != NULL)
    {
        node->open_count++;
    }
    dmosi_mutex_unlock(g_devfs_mutex);
    return node;
}

/**
 * @brief Release a reference taken by find_and_ref_driver_node(), freeing
 *        the node if process_device_unavailable() already removed it and
 *        this was the last handle still holding it open
 *
 * @param node Node to release, or NULL (a no-op, for callers that may not
 *             have obtained one)
 */
static void release_driver_node_ref( driver_node_t* node )
{
    if (node == NULL)
    {
        return;
    }

    dmosi_mutex_lock(g_devfs_mutex);
    node->open_count--;
    bool free_now = node->removed && node->open_count == 0;
    bool free_context = free_now && node->free_context_on_release;
    driver_node_t* owner = free_now ? node->context_owner : NULL;
    dmosi_mutex_unlock(g_devfs_mutex);

    if (free_now)
    {
        // The last reference to a driver removed with its configuration directory
        // (see remove_config_dir_drivers()): every node sharing its context is gone.
        if (free_context)
        {
            dmod_dmdrvi_free_t dmdrvi_free = Dmod_GetDifFunction(node->driver, dmod_dmdrvi_free_sig);
            if (dmdrvi_free != NULL)
            {
                dmdrvi_free(node->driver_context);
            }
            cleanup_driver_module(Dmod_GetName(node->driver), node->was_loaded, node->was_enabled);
        }
        free_driver_node(node);
        release_driver_node_ref(owner);
    }
}

/**
 * @brief Get file statistics from a driver
 */
static int driver_stat( driver_node_t* context, const char* path, dmdrvi_stat_t* stat )
{
    if (context == NULL || stat == NULL)
    {
        return DMFSI_ERR_INVALID;
    }

    if (context->is_builtin)
    {
        // /dev/null: empty, regular, readable/writable file
        memset(stat, 0, sizeof(*stat));
        if (context->is_devkey)
        {
            // The device secret: a regular file of its size, readable by its owner only
            stat->size = context->secret_size;
            stat->mode = 0100000 | 0400;
        }
        return DMFSI_OK;
    }

    dmod_dmdrvi_stat_t dmdrvi_stat = Dmod_GetDifFunction(context->driver, dmod_dmdrvi_stat_sig);
    if (dmdrvi_stat == NULL)
    {
        DMOD_LOG_ERROR("Driver module does not implement dmdrvi_stat\n");
        return DMFSI_ERR_NOT_FOUND;
    }

    if (context->is_partition)
    {
        // The driver only knows the whole device: its mode, our size.
        int result = dmdrvi_stat(context->driver_context, context->parent_path, stat);
        if (result == 0)
        {
            stat->size = context->part_length;
        }
        return result;
    }

    return dmdrvi_stat(context->driver_context, path, stat);
}

/**
 * @brief Compare two device numbers for equality
 *
 * Only the fields flagged as valid in `flags` are compared, matching how
 * drivers report which of major/minor/alt_name they actually use.
 */
static bool dev_num_equal( const dmdrvi_dev_num_t* a, const dmdrvi_dev_num_t* b )
{
    if (a->flags != b->flags)
    {
        return false;
    }
    if ((a->flags & DMDRVI_NUM_MAJOR) != 0 && a->major != b->major)
    {
        return false;
    }
    if ((a->flags & DMDRVI_NUM_MINOR) != 0 && a->minor != b->minor)
    {
        return false;
    }
    if ((a->flags & DMDRVI_NUM_ALT_NAME) != 0 && strcmp(a->alt_name, b->alt_name) != 0)
    {
        return false;
    }
    return true;
}

/**
 * @brief Compare a driver node's driver_context against a target dmdrvi_context_t
 *
 * Matches the node that originally called dmdrvi_create() as well as any
 * dynamic (hot-plugged) nodes sharing that same context.
 */
static int compare_driver_context( const void* data, const void* user_data )
{
    const driver_node_t* node = (const driver_node_t*)data;
    if (node == NULL || user_data == NULL || node->is_partition)
    {
        return -1;
    }
    return (node->driver_context == (dmdrvi_context_t)user_data) ? 0 : -1;
}

/**
 * @brief Compare a driver node against a (context, dev_num) lookup, matching
 *        only dynamic (hot-plugged) nodes
 */
static int compare_dynamic_device( const void* data, const void* user_data )
{
    const driver_node_t* node = (const driver_node_t*)data;
    const dynamic_device_lookup_t* lookup = (const dynamic_device_lookup_t*)user_data;
    if (node == NULL || lookup == NULL || !node->is_dynamic)
    {
        return -1;
    }
    if (node->driver_context != lookup->context)
    {
        return -1;
    }
    return dev_num_equal(&node->dev_num, lookup->dev_num) ? 0 : -1;
}

/**
 * @brief Compare a mount (dmfsi_context_t) against a target pointer
 */
static int compare_mount_context( const void* data, const void* user_data )
{
    return (data == user_data) ? 0 : -1;
}

/**
 * @brief Match the mount (dmfsi_context_t) whose driver list contains a node
 *        for the given dmdrvi_context_t
 */
static int compare_mount_owns_context( const void* data, const void* user_data )
{
    const struct dmfsi_context* mount = (const struct dmfsi_context*)data;
    if (mount == NULL || user_data == NULL)
    {
        return -1;
    }
    return (dmlist_find(mount->drivers, user_data, compare_driver_context) != NULL) ? 0 : -1;
}

/**
 * @brief Match the mount (dmfsi_context_t) whose driver list contains a
 *        dynamic device for the given (context, dev_num) lookup
 */
static int compare_mount_owns_dynamic_device( const void* data, const void* user_data )
{
    const struct dmfsi_context* mount = (const struct dmfsi_context*)data;
    if (mount == NULL || user_data == NULL)
    {
        return -1;
    }
    return (dmlist_find(mount->drivers, user_data, compare_dynamic_device) != NULL) ? 0 : -1;
}

/**
 * @brief Append one hot-plug event to g_hotplug_events and wake the worker
 *
 * The event is heap-allocated because dmlist stores pointers rather than
 * copying elements by value, unlike the fixed-size dmosi_queue_t this used
 * to be. That also means the queue only fails to grow if the allocation
 * itself fails (true OOM) - a burst of hot-plug notifications can no longer
 * overflow a hard-coded queue length and get silently dropped.
 *
 * @return true if the event was queued, false on allocation failure.
 */
static bool queue_hotplug_event( dmdrvi_context_t context, const dmdrvi_dev_num_t* dev_num, bool available )
{
    hotplug_event_t* event = Dmod_Malloc(sizeof(hotplug_event_t));
    if (event == NULL)
    {
        return false;
    }

    event->context = context;
    event->dev_num = *dev_num;
    event->available = available;
    event->mounted = NULL;
    event->config_dir = NULL;

    dmosi_mutex_lock(g_hotplug_mutex);
    bool queued = dmlist_push_back(g_hotplug_events, event);
    dmosi_mutex_unlock(g_hotplug_mutex);

    if (!queued)
    {
        Dmod_Free(event);
        return false;
    }

    dmosi_semaphore_post(g_hotplug_semaphore, 1);
    return true;
}

/**
 * @brief MAL implementation of dmdrvi_device_available()
 *
 * Called by a driver to announce that a new device (e.g. a hot-plugged
 * sub-device or a dynamically discovered channel) became available within
 * a driver context it previously created via dmdrvi_create(). Only queues the
 * event for the hot-plug worker thread - see process_device_available() for
 * the actual work - so the calling driver never blocks on it.
 */
void dmdrvi_device_available( dmdrvi_context_t context, const dmdrvi_dev_num_t* dev_num )
{
    if (context == NULL || dev_num == NULL)
    {
        DMOD_LOG_ERROR("dmdrvi_device_available: invalid arguments\n");
        return;
    }

    if (!queue_hotplug_event(context, dev_num, true))
    {
        DMOD_LOG_ERROR("dmdrvi_device_available: failed to allocate hot-plug event, event dropped\n");
    }
}

/**
 * @brief MAL implementation of dmdrvi_device_unavailable()
 *
 * Counterpart of dmdrvi_device_available(): queues removal of the device file
 * exposed for a previously announced device. See process_device_unavailable().
 */
void dmdrvi_device_unavailable( dmdrvi_context_t context, const dmdrvi_dev_num_t* dev_num )
{
    if (context == NULL || dev_num == NULL)
    {
        DMOD_LOG_ERROR("dmdrvi_device_unavailable: invalid arguments\n");
        return;
    }

    if (!queue_hotplug_event(context, dev_num, false))
    {
        DMOD_LOG_ERROR("dmdrvi_device_unavailable: failed to allocate hot-plug event, event dropped\n");
    }
}

/**
 * @brief Combine this mount's own absolute path with a path relative to it
 *
 * Used by notify_driver_path_ready() to build the path pushed to a driver.
 *
 * @return 0 on success, negative value on failure (buffer too small)
 */
static int build_absolute_path( const char* mount_path, const char* node_path, char* out, size_t out_size )
{
    bool mount_is_root = (strcmp(mount_path, ROOT_DIRECTORY_NAME) == 0);
    int written = mount_is_root
        ? Dmod_SnPrintf(out, out_size, "%s", node_path)
        : Dmod_SnPrintf(out, out_size, "%s%s", mount_path, node_path);

    if (written < 0 || (size_t)written >= out_size)
    {
        DMOD_LOG_ERROR("build_absolute_path: path buffer too small\n");
        return -1;
    }

    return 0;
}

/**
 * @brief Push a device's now-known absolute path to its driver, if implemented
 *
 * The node is reported to libsystemd afterwards, by report_node_ready() -
 * once its friends are known too (see the callers).
 *
 * Called once dmdevfs itself is ready (mount->ready) and `node` is
 * registered - either while flushing already-registered devices from
 * dmfsi_dmdevfs_mounted(), or immediately upon registering a device that
 * arrives after dmdevfs is already mounted (hot-plug, or any future
 * runtime-added driver configuration).
 *
 * Must be called without g_devfs_mutex held: it calls into the driver's own
 * dif implementation.
 */
static void notify_driver_path_ready( const char* mount_path, driver_node_t* node )
{
    if (node->is_builtin)
    {
        // No driver module behind a built-in device to notify
        return;
    }

    path_t abs_path;
    if (build_absolute_path(mount_path, node->path, abs_path, sizeof(abs_path)) != 0)
    {
        DMOD_LOG_ERROR("notify_driver_path_ready: failed to build absolute path for %s\n", node->path);
        return;
    }

    dmod_dmdrvi_path_ready_t path_ready = Dmod_GetDifFunction(node->driver, dmod_dmdrvi_path_ready_sig);
    if (path_ready != NULL)
    {
        path_ready(node->driver_context, &node->dev_num, abs_path);
    }
}

/**
 * @brief Report a node to libsystemd (see report_node_added())
 *
 * Called after notify_driver_path_ready() and after the node's friends were
 * broadcast: the driver has seen its own path - a service started for the
 * node may open it right away - and knows its friends, which the class probe
 * may need (a codec answers DMDRVI_IOCTL_AUDIO_GET_INFO over its I2C bus
 * friend).
 *
 * Must be called without g_devfs_mutex held (driver code, libsystemd).
 */
static void report_node_ready( const char* mount_path, driver_node_t* node )
{
    if (node->is_builtin)
    {
        return;
    }

    path_t abs_path;
    if (build_absolute_path(mount_path, node->path, abs_path, sizeof(abs_path)) != 0)
    {
        DMOD_LOG_ERROR("report_node_ready: failed to build absolute path for %s\n", node->path);
        return;
    }
    report_node_added(abs_path, node);
}

/**
 * @brief Read the report= key of a device configuration (see DMDEVFS_REPORT_KEY)
 *
 * Looked up exactly like friends_group: in the active section for
 * section-based configurations, in [main] (falling back to the global
 * section) for single-driver files.
 *
 * @return DMDEVFS_REPORT_* mask; DMDEVFS_REPORT_ALL when absent or unknown
 *         (the latter logged).
 */
static uint8_t read_report_mask( dmini_context_t config_ctx, const char* section_name, const char* driver_name )
{
    const char* value = section_name != NULL
        ? dmini_get_string(config_ctx, NULL, DMDEVFS_REPORT_KEY, NULL)
        : dmini_get_string(config_ctx, INI_MAIN_SECTION, DMDEVFS_REPORT_KEY,
              dmini_get_string(config_ctx, NULL, DMDEVFS_REPORT_KEY, NULL));

    if (value == NULL || strcmp(value, "all") == 0)
    {
        return DMDEVFS_REPORT_ALL;
    }
    if (strcmp(value, "none") == 0)
    {
        return 0;
    }
    if (strcmp(value, DMDEVFS_CLASS_MONITOR) == 0)
    {
        return DMDEVFS_REPORT_MONITOR;
    }
    if (strcmp(value, DMDEVFS_CLASS_BLOCK) == 0)
    {
        return DMDEVFS_REPORT_BLOCK;
    }
    if (strcmp(value, DMDEVFS_CLASS_DISPLAY) == 0)
    {
        return DMDEVFS_REPORT_DISPLAY;
    }
    if (strcmp(value, DMDEVFS_CLASS_INPUT) == 0)
    {
        return DMDEVFS_REPORT_INPUT;
    }
    if (strcmp(value, DMDEVFS_CLASS_AUDIO) == 0)
    {
        return DMDEVFS_REPORT_AUDIO;
    }
    if (strcmp(value, DMDEVFS_CLASS_RTC) == 0)
    {
        return DMDEVFS_REPORT_RTC;
    }
    if (strcmp(value, DMDEVFS_CLASS_LORA) == 0)
    {
        return DMDEVFS_REPORT_LORA;
    }

    DMOD_LOG_WARN("Unknown %s=%s for driver %s, reporting all classes\n", DMDEVFS_REPORT_KEY, value, driver_name);
    return DMDEVFS_REPORT_ALL;
}

/**
 * @brief Build the libsystemd device name of a node from its mount-relative path
 *
 * "/dmsdio0/0" -> "dmsdio0_0": the leading '/' is dropped and every other '/'
 * becomes '_', since the name ends up in unit names ("dmdevmon@dmsdio0_0").
 */
static void build_report_name( const char* node_path, char* out, size_t out_size )
{
    const char* src = (node_path[0] == '/') ? node_path + 1 : node_path;
    size_t i = 0;
    for ( ; src[i] != '\0' && i + 1 < out_size; i++)
    {
        out[i] = (src[i] == '/') ? '_' : src[i];
    }
    out[i] = '\0';
}

/**
 * @brief Ask a node's driver which classes the node belongs to
 *
 * Opens the node read-only through its driver, issues
 * DMDRVI_IOCTL_MONITOR_GET_POLICY, DMDRVI_IOCTL_BLOCK_GET_INFO,
 * DMDRVI_IOCTL_GFX_GET_INFO, DMDRVI_IOCTL_INPUT_GET_INFO and/or
 * DMDRVI_IOCTL_AUDIO_GET_INFO (only those
 * allowed by @p wanted) and closes it again. A driver that cannot be opened,
 * or answers none of them, yields 0 - nothing is reported for it.
 *
 * Must be called without g_devfs_mutex held (driver code).
 */
static uint8_t probe_node_classes( driver_node_t* node, uint8_t wanted )
{
    dmod_dmdrvi_open_t dmdrvi_open = Dmod_GetDifFunction(node->driver, dmod_dmdrvi_open_sig);
    dmod_dmdrvi_ioctl_t dmdrvi_ioctl = Dmod_GetDifFunction(node->driver, dmod_dmdrvi_ioctl_sig);
    dmod_dmdrvi_close_t dmdrvi_close = Dmod_GetDifFunction(node->driver, dmod_dmdrvi_close_sig);
    if (wanted == 0 || dmdrvi_open == NULL || dmdrvi_ioctl == NULL || dmdrvi_close == NULL)
    {
        return 0;
    }

    void* handle = dmdrvi_open(node->driver_context, DMDRVI_O_RDONLY, &node->dev_num);
    if (handle == NULL)
    {
        return 0;
    }

    uint8_t classes = 0;
    dmdrvi_monitor_policy_t policy;
    if ((wanted & DMDEVFS_REPORT_MONITOR) != 0 &&
        dmdrvi_ioctl(node->driver_context, handle, DMDRVI_IOCTL_MONITOR_GET_POLICY, &policy) == 0)
    {
        classes |= DMDEVFS_REPORT_MONITOR;
    }
    dmdrvi_block_info_t info;
    if ((wanted & DMDEVFS_REPORT_BLOCK) != 0 &&
        dmdrvi_ioctl(node->driver_context, handle, DMDRVI_IOCTL_BLOCK_GET_INFO, &info) == 0)
    {
        classes |= DMDEVFS_REPORT_BLOCK;
    }
    dmdrvi_gfx_info_t gfx;
    if ((wanted & DMDEVFS_REPORT_DISPLAY) != 0 &&
        dmdrvi_ioctl(node->driver_context, handle, DMDRVI_IOCTL_GFX_GET_INFO, &gfx) == 0)
    {
        classes |= DMDEVFS_REPORT_DISPLAY;
    }
    dmdrvi_input_info_t input;
    if ((wanted & DMDEVFS_REPORT_INPUT) != 0 &&
        dmdrvi_ioctl(node->driver_context, handle, DMDRVI_IOCTL_INPUT_GET_INFO, &input) == 0)
    {
        classes |= DMDEVFS_REPORT_INPUT;
    }
    dmdrvi_audio_info_t audio;
    if ((wanted & DMDEVFS_REPORT_AUDIO) != 0 &&
        dmdrvi_ioctl(node->driver_context, handle, DMDRVI_IOCTL_AUDIO_GET_INFO, &audio) == 0)
    {
        classes |= DMDEVFS_REPORT_AUDIO;
    }

    // GET_INFO works even on an unset clock: the UTC service must still bind.
    dmdrvi_rtc_info_t rtc;
    if ((wanted & DMDEVFS_REPORT_RTC) != 0 &&
        dmdrvi_ioctl(node->driver_context, handle, DMDRVI_IOCTL_RTC_GET_INFO, &rtc) == 0)
    {
        classes |= DMDEVFS_REPORT_RTC;
    }

    dmdrvi_lora_info_t lora;
    if ((wanted & DMDEVFS_REPORT_LORA) != 0 &&
        dmdrvi_ioctl(node->driver_context, handle, DMDRVI_IOCTL_LORA_GET_INFO, &lora) == 0)
    {
        classes |= DMDEVFS_REPORT_LORA;
    }

    dmdrvi_close(node->driver_context, handle);
    return classes;
}

/**
 * @brief Report one class of a node to libsystemd, logging unexpected failures
 *
 * -ENOENT from libsystemd only means that no rule matches (yet) - libsystemd
 * remembers the device and replays it once rules are loaded - and -ESRCH on
 * removal that the unit was not running; neither is an error here.
 */
static void report_node_class( const char* device_class, const char* name, const char* abs_path, bool added )
{
    int ret = added ? libsystemd_notify_device_added(device_class, name, abs_path)
                    : libsystemd_notify_device_removed(device_class, name);
    if (ret != 0 && ret != -ENOENT && ret != -ESRCH)
    {
        DMOD_LOG_WARN("libsystemd %s notice for %s device %s failed: %d\n",
                      added ? "added" : "removed", device_class, name, ret);
    }
}

/**
 * @brief Report a node whose absolute path just became known to libsystemd
 *
 * Probes the node (probe_node_classes(), limited by its report= mask) and
 * reports it under every class it answered to, remembering them in
 * driver_node_t::reported for report_node_removed(). A node already reported
 * is left alone.
 *
 * Must be called without g_devfs_mutex held: it calls into driver code and
 * libsystemd, which may synchronously start a service that opens the node.
 */
static void report_node_added( const char* abs_path, driver_node_t* node )
{
    dmosi_mutex_lock(g_devfs_mutex);
    bool already = (node->reported != 0);
    uint8_t wanted = node->report_mask;
    dmosi_mutex_unlock(g_devfs_mutex);
    if (already)
    {
        return;
    }

    // A partition is a block device by construction; its driver only knows
    // the whole device, so it is not probed.
    uint8_t classes = node->is_partition ? (uint8_t)(wanted & DMDEVFS_REPORT_BLOCK)
                                         : probe_node_classes(node, wanted);
    if (classes == 0)
    {
        return;
    }

    dmosi_mutex_lock(g_devfs_mutex);
    node->reported = classes;
    dmosi_mutex_unlock(g_devfs_mutex);

    path_t name;
    build_report_name(node->path, name, sizeof(name));
    if ((classes & DMDEVFS_REPORT_MONITOR) != 0)
    {
        report_node_class(DMDEVFS_CLASS_MONITOR, name, abs_path, true);
    }
    if ((classes & DMDEVFS_REPORT_BLOCK) != 0)
    {
        report_node_class(DMDEVFS_CLASS_BLOCK, name, abs_path, true);
    }
    if ((classes & DMDEVFS_REPORT_DISPLAY) != 0)
    {
        report_node_class(DMDEVFS_CLASS_DISPLAY, name, abs_path, true);
    }
    if ((classes & DMDEVFS_REPORT_INPUT) != 0)
    {
        report_node_class(DMDEVFS_CLASS_INPUT, name, abs_path, true);
    }
    if ((classes & DMDEVFS_REPORT_AUDIO) != 0)
    {
        report_node_class(DMDEVFS_CLASS_AUDIO, name, abs_path, true);
    }
    if ((classes & DMDEVFS_REPORT_RTC) != 0)
    {
        report_node_class(DMDEVFS_CLASS_RTC, name, abs_path, true);
    }
    if ((classes & DMDEVFS_REPORT_LORA) != 0)
    {
        report_node_class(DMDEVFS_CLASS_LORA, name, abs_path, true);
    }
}

/**
 * @brief Report the removal of a node to libsystemd, for every class it was reported under
 *
 * libsystemd stops the units started for it - gracefully, so this may block
 * for up to their stop_timeout_ms. Must be called without g_devfs_mutex held.
 */
static void report_node_removed( driver_node_t* node )
{
    dmosi_mutex_lock(g_devfs_mutex);
    uint8_t classes = node->reported;
    node->reported = 0;
    dmosi_mutex_unlock(g_devfs_mutex);
    if (classes == 0)
    {
        return;
    }

    path_t name;
    build_report_name(node->path, name, sizeof(name));
    if ((classes & DMDEVFS_REPORT_LORA) != 0)
    {
        report_node_class(DMDEVFS_CLASS_LORA, name, NULL, false);
    }
    if ((classes & DMDEVFS_REPORT_RTC) != 0)
    {
        report_node_class(DMDEVFS_CLASS_RTC, name, NULL, false);
    }
    if ((classes & DMDEVFS_REPORT_AUDIO) != 0)
    {
        report_node_class(DMDEVFS_CLASS_AUDIO, name, NULL, false);
    }
    if ((classes & DMDEVFS_REPORT_INPUT) != 0)
    {
        report_node_class(DMDEVFS_CLASS_INPUT, name, NULL, false);
    }
    if ((classes & DMDEVFS_REPORT_DISPLAY) != 0)
    {
        report_node_class(DMDEVFS_CLASS_DISPLAY, name, NULL, false);
    }
    if ((classes & DMDEVFS_REPORT_BLOCK) != 0)
    {
        report_node_class(DMDEVFS_CLASS_BLOCK, name, NULL, false);
    }
    if ((classes & DMDEVFS_REPORT_MONITOR) != 0)
    {
        report_node_class(DMDEVFS_CLASS_MONITOR, name, NULL, false);
    }
}

// ============================================================================
//                      Friends of a node (DMDRVI_IOCTL_DEVFS_GET_FRIEND)
// ============================================================================

typedef struct
{
    driver_node_t*          self;
    uint32_t                index;          // Members still to skip
    driver_node_t*          found;
} friend_lookup_t;

/**
 * @brief dmlist_foreach() callback: the index-th other member of a friends group
 */
static bool find_friend( void* data, void* user_data )
{
    driver_node_t* node = (driver_node_t*)data;
    friend_lookup_t* lookup = (friend_lookup_t*)user_data;
    if (node == lookup->self || node->removed || node->is_builtin || node->friends_group == NULL ||
        strcmp(node->friends_group, lookup->self->friends_group) != 0)
    {
        return true;
    }
    if (lookup->index > 0)
    {
        lookup->index--;
        return true;
    }
    lookup->found = node;
    return false;
}

/**
 * @brief Copy @p len bytes of @p src and a terminator into @p dst, if it fits
 */
static bool copy_out( char* dst, size_t dst_size, const char* src, size_t len )
{
    if (dst == NULL || dst_size <= len)
    {
        return false;
    }
    memcpy(dst, src, len);
    dst[len] = '\0';
    return true;
}

/**
 * @brief Answer DMDRVI_IOCTL_DEVFS_GET_FRIEND for @p node - never passed to its driver
 *
 * Writes straight into the caller's buffers - no length limit of its own.
 * Everything is done under g_devfs_mutex; no driver code and no logging is
 * called while it is held.
 *
 * @return 0, -ENOENT when there is no member arg->index (or no group),
 *         -ERANGE when a buffer is too small (lengths filled in), -EINVAL
 *         for a NULL arg
 */
static int get_friend( dmfsi_context_t mount, driver_node_t* node, dmdrvi_devfs_friend_t* arg )
{
    if (arg == NULL)
    {
        return -EINVAL;
    }
    arg->path_length = 0;
    arg->role_length = 0;

    friend_lookup_t lookup = { .self = node, .index = arg->index, .found = NULL };
    int ret = -ENOENT;
    dmosi_mutex_lock(g_devfs_mutex);
    if (mount->ready && node->friends_group != NULL)
    {
        dmlist_foreach(mount->drivers, find_friend, &lookup);
    }
    if (lookup.found != NULL)
    {
        /* Absolute path: the mount path (nothing for "/") followed by the node path */
        const char* prefix = (strcmp(mount->mount_path, ROOT_DIRECTORY_NAME) == 0) ? "" : mount->mount_path;
        const char* role = (lookup.found->friend_role != NULL) ? lookup.found->friend_role : "";
        size_t prefix_len = strlen(prefix);
        size_t node_len = strlen(lookup.found->path);
        arg->path_length = prefix_len + node_len;
        arg->role_length = strlen(role);

        bool fits = arg->path != NULL && arg->path_size > arg->path_length &&
                    arg->role != NULL && arg->role_size > arg->role_length;
        if (fits)
        {
            memcpy(arg->path, prefix, prefix_len);
            (void)copy_out(arg->path + prefix_len, arg->path_size - prefix_len, lookup.found->path, node_len);
            (void)copy_out(arg->role, arg->role_size, role, arg->role_length);
        }
        ret = fits ? 0 : -ERANGE;
    }
    dmosi_mutex_unlock(g_devfs_mutex);
    return ret;
}

/**
 * @brief Answer DMDRVI_IOCTL_DEVFS_GET_GROUP for @p node - never passed to its driver
 *
 * The name of the node's friends_group, "" when it has none.
 *
 * @return 0, -ERANGE when the name does not fit (nothing is copied), -EINVAL for a NULL arg
 */
static int get_group( driver_node_t* node, dmdrvi_devfs_group_t* arg )
{
    if (arg == NULL)
    {
        return -EINVAL;
    }
    arg->name[0] = '\0';
    int ret = 0;
    dmosi_mutex_lock(g_devfs_mutex);
    if (node->friends_group != NULL)
    {
        size_t length = strlen(node->friends_group);
        if (length < sizeof(arg->name))
        {
            memcpy(arg->name, node->friends_group, length + 1U);
        }
        else
        {
            ret = -ERANGE;
        }
    }
    dmosi_mutex_unlock(g_devfs_mutex);
    return ret;
}

// ============================================================================
//                      Partitions
// ============================================================================

/**
 * @brief Map a request at @p offset on a node to its device offset
 *
 * Identity for ordinary nodes. For a partition the offset is shifted by
 * part_offset and @p size is clipped to the partition's end.
 *
 * @return false when @p offset is at or past the end of the partition.
 */
static bool map_node_offset( const driver_node_t* node, dmfsi_offset_t offset, size_t* size, dmdrvi_offset_t* device_offset )
{
    if (!node->is_partition)
    {
        *device_offset = offset;
        return true;
    }
    if (offset < 0 || (dmdrvi_size_t)offset >= node->part_length)
    {
        return false;
    }
    dmdrvi_size_t left = node->part_length - (dmdrvi_size_t)offset;
    if ((dmdrvi_size_t)*size > left)
    {
        *size = (size_t)left;
    }
    *device_offset = node->part_offset + offset;
    return true;
}

/**
 * @brief Write through the node's driver at the handle's offset
 *
 * A partition is a window onto its parent device: the offset is shifted, the
 * size clipped, and nothing is written past its end.
 *
 * @return DMFSI_OK with @p bytes_written set, or a DMFSI error code.
 */
static int write_to_driver( file_handle_t* handle, const void* buffer, size_t size, dmdrvi_ssize_t* bytes_written )
{
    dmod_dmdrvi_write_t dmdrvi_write = handle->dmdrvi_write;
    if(dmdrvi_write == NULL)
    {
        DMOD_LOG_ERROR("Driver does not implement dmdrvi_write\n");
        return DMFSI_ERR_NOT_FOUND;
    }

    size_t request = size;
    dmdrvi_offset_t device_offset = 0;
    if(!map_node_offset(handle->driver, handle->offset, &request, &device_offset))
    {
        return DMFSI_ERR_NO_SPACE;
    }
    // dmdrvi_write (2.0) returns bytes written or a negative errno
    *bytes_written = dmdrvi_write(handle->driver->driver_context, handle->driver_handle, buffer, request, device_offset);
    return (*bytes_written < 0) ? DMFSI_ERR_GENERAL : DMFSI_OK;
}

/**
 * @brief ioctl on a partition node
 *
 * Only the standard block commands make sense on a partition, translated to
 * its window: GET_INFO reports the partition's block count, ERASE/DISCARD
 * ranges must lie inside the partition and are shifted onto the device.
 * Everything else (monitor and driver private commands) would act on the
 * whole device and is refused with -ENOTTY.
 */
static int partition_ioctl( file_handle_t* handle, dmod_dmdrvi_ioctl_t dmdrvi_ioctl, int request, void* arg )
{
    driver_node_t* node = handle->driver;
    if (request == DMDRVI_IOCTL_BLOCK_GET_INFO)
    {
        dmdrvi_block_info_t* info = (dmdrvi_block_info_t*)arg;
        int ret = (info != NULL) ? dmdrvi_ioctl(node->driver_context, handle->driver_handle, request, info) : -EINVAL;
        if (ret == 0 && info->logical_block_size != 0)
        {
            info->block_count = node->part_length / info->logical_block_size;
        }
        return ret;
    }
    if (request == DMDRVI_IOCTL_BLOCK_ERASE || request == DMDRVI_IOCTL_BLOCK_DISCARD)
    {
        const dmdrvi_block_range_t* range = (const dmdrvi_block_range_t*)arg;
        if (range == NULL || range->offset < 0 || (dmdrvi_size_t)range->offset > node->part_length ||
            range->length > node->part_length - (dmdrvi_size_t)range->offset)
        {
            return -EINVAL;
        }
        dmdrvi_block_range_t device_range = { .offset = range->offset + node->part_offset, .length = range->length };
        return dmdrvi_ioctl(node->driver_context, handle->driver_handle, request, &device_range);
    }
    return -ENOTTY;
}

/**
 * @brief State of one scan_partitions() pass
 */
typedef struct
{
    driver_node_t*      parent;
    dmod_dmdrvi_read_t  read;
    void*               handle;      // Driver handle on the parent device
    uint32_t            block_size;
    dmlist_context_t*   found;       // New partition nodes, not yet published
} partition_scan_t;

/**
 * @brief dmpart_read_t through the parent's driver
 */
static int partition_read( void* ctx, uint64_t offset, void* buffer, size_t size )
{
    partition_scan_t* scan = (partition_scan_t*)ctx;
    dmdrvi_ssize_t ret = scan->read(scan->parent->driver_context, scan->handle, buffer, size, (dmdrvi_offset_t)offset);
    return (ret == (dmdrvi_ssize_t)size) ? 0 : -EIO;
}

/**
 * @brief Create the node of partition @p number of @p parent ("<parent path>p<number>")
 */
static driver_node_t* create_partition_node( const driver_node_t* parent, uint32_t number, uint64_t offset, uint64_t length )
{
    driver_node_t* node = Dmod_Malloc(sizeof(driver_node_t));
    if (node == NULL)
    {
        return NULL;
    }
    memset(node, 0, sizeof(*node));
    node->driver_context = parent->driver_context;
    node->driver = parent->driver;
    node->dev_num = parent->dev_num;
    node->is_partition = true;
    node->part_offset = (dmdrvi_offset_t)offset;
    node->part_length = (dmdrvi_size_t)length;
    node->report_mask = parent->report_mask;
    node->parent_path = Dmod_StrDup(parent->path);

    int written = Dmod_SnPrintf(node->path, sizeof(node->path), "%sp%u", parent->path, (unsigned)number);
    if (node->parent_path == NULL || written < 0 || (size_t)written >= sizeof(node->path))
    {
        free_driver_node(node);
        return NULL;
    }
    return node;
}

/**
 * @brief dmpart_found_t collecting partition nodes
 */
static bool on_partition_found( void* ctx, uint32_t number, uint64_t first_lba, uint64_t lba_count )
{
    partition_scan_t* scan = (partition_scan_t*)ctx;
    driver_node_t* node = create_partition_node(scan->parent, number,
                                                first_lba * scan->block_size, lba_count * scan->block_size);
    if (node == NULL || !dmlist_push_back(scan->found, node))
    {
        DMOD_LOG_ERROR("Failed to create node for partition %u of %s\n", (unsigned)number, scan->parent->path);
        free_driver_node(node);
    }
    return true;
}

/**
 * @brief Read the partition table of a block node through its driver
 *
 * @return List of new (unpublished) partition nodes, or NULL when the node is
 *         no block device or cannot be read. Empty for a medium without a
 *         partition table.
 */
static dmlist_context_t* find_partitions( driver_node_t* node )
{
    dmod_dmdrvi_open_t dmdrvi_open = Dmod_GetDifFunction(node->driver, dmod_dmdrvi_open_sig);
    dmod_dmdrvi_ioctl_t dmdrvi_ioctl = Dmod_GetDifFunction(node->driver, dmod_dmdrvi_ioctl_sig);
    dmod_dmdrvi_read_t dmdrvi_read = Dmod_GetDifFunction(node->driver, dmod_dmdrvi_read_sig);
    dmod_dmdrvi_close_t dmdrvi_close = Dmod_GetDifFunction(node->driver, dmod_dmdrvi_close_sig);
    if (dmdrvi_open == NULL || dmdrvi_ioctl == NULL || dmdrvi_read == NULL || dmdrvi_close == NULL)
    {
        return NULL;
    }

    void* handle = dmdrvi_open(node->driver_context, DMDRVI_O_RDONLY, &node->dev_num);
    if (handle == NULL)
    {
        return NULL;
    }
    dmlist_context_t* found = NULL;
    dmdrvi_block_info_t info;
    if (dmdrvi_ioctl(node->driver_context, handle, DMDRVI_IOCTL_BLOCK_GET_INFO, &info) == 0 &&
        (found = dmlist_create()) != NULL)
    {
        partition_scan_t scan = { node, dmdrvi_read, handle, info.logical_block_size, found };
        dmpart_medium_t medium = { partition_read, &scan, info.logical_block_size, info.block_count };
        dmpart_info_t table;
        if (dmpart_scan(&medium, on_partition_found, &scan, &table) == -ENOMEM)
        {
            DMOD_LOG_ERROR("Out of memory reading the partition table of %s\n", node->path);
        }
    }
    dmdrvi_close(node->driver_context, handle);
    return found;
}

/**
 * @brief Insert one partition node into its (still live) mount and report it
 */
static void publish_partition( dmfsi_context_t mount, const char* mount_path, driver_node_t* partition )
{
    dmosi_mutex_lock(g_devfs_mutex);
    // Only compared, never dereferenced, until proven live (see process_device_available()).
    bool live = dmlist_find(g_dmdevfs_mounts, mount, compare_mount_context) != NULL;
    bool taken = live && dmlist_find(mount->drivers, partition->path, compare_driver_node_path) != NULL;
    bool inserted = live && !taken && dmlist_push_back(mount->drivers, partition);
    dmosi_mutex_unlock(g_devfs_mutex);

    if (!inserted)
    {
        free_driver_node(partition);
        return;
    }
    path_t abs_path;
    if (build_absolute_path(mount_path, partition->path, abs_path, sizeof(abs_path)) == 0)
    {
        report_node_added(abs_path, partition);
    }
    DMOD_LOG_INFO("Partition available: %s\n", partition->path);
}

/**
 * @brief Expose the partitions of a block node as nodes of their own
 *
 * Called once the node's absolute path is known (the same places as
 * notify_driver_path_ready()). "/dmsdio0/0" with an MBR or GPT gets
 * "/dmsdio0/0p1", "/dmsdio0/0p2", ... next to it; a medium without a table
 * (superfloppy, blank) gets none. Partition nodes are reported to libsystemd
 * as "block" and withdrawn together with their parent
 * (remove_partitions_of()).
 *
 * Always runs after report_node_ready(), whose report_node_added() has
 * already probed the node: only a node reported as "block" is opened
 * again to read its table. Every other node (tty, gpio, dma, ...) is left
 * alone - a second open of each would be wasted, and fails loudly for
 * drivers that open exclusively (e.g. a dmdma stream leased by another
 * driver, or telnetd, which hangs up a connection when its node is
 * closed). A node whose report= excludes "block" gets no partition nodes.
 *
 * Must be called without g_devfs_mutex held (driver code).
 */
static void scan_partitions( dmfsi_context_t mount, const char* mount_path, driver_node_t* node )
{
    if (node == NULL || node->is_builtin || node->is_partition)
    {
        return;
    }
    dmosi_mutex_lock(g_devfs_mutex);
    bool is_block = (node->reported & DMDEVFS_REPORT_BLOCK) != 0;
    dmosi_mutex_unlock(g_devfs_mutex);
    if (!is_block)
    {
        return;
    }
    dmlist_context_t* found = find_partitions(node);
    if (found == NULL)
    {
        return;
    }
    driver_node_t* partition;
    while ((partition = (driver_node_t*)dmlist_pop_front(found)) != NULL)
    {
        publish_partition(mount, mount_path, partition);
    }
    dmlist_destroy(found);
}

/**
 * @brief dmlist compare function matching the partition nodes of one device
 */
static int compare_partition_of( const void* data, const void* user_data )
{
    const driver_node_t* node = (const driver_node_t*)data;
    const dynamic_device_lookup_t* lookup = (const dynamic_device_lookup_t*)user_data;
    if (node == NULL || lookup == NULL || !node->is_partition || node->driver_context != lookup->context)
    {
        return -1;
    }
    return dev_num_equal(&node->dev_num, lookup->dev_num) ? 0 : -1;
}

/**
 * @brief Withdraw every partition node of a device that went away
 *
 * Same life cycle as the device node itself (see process_device_unavailable()):
 * unpublished under the lock, reported removed without it, freed once the last
 * open handle is closed. Must be called without g_devfs_mutex held.
 */
static void remove_partitions_of( dmfsi_context_t mount, const dynamic_device_lookup_t* lookup )
{
    for (;;)
    {
        dmosi_mutex_lock(g_devfs_mutex);
        bool live = dmlist_find(g_dmdevfs_mounts, mount, compare_mount_context) != NULL;
        driver_node_t* partition = live ? (driver_node_t*)dmlist_find(mount->drivers, lookup, compare_partition_of) : NULL;
        if (partition != NULL)
        {
            dmlist_remove(mount->drivers, partition, compare_driver);
            partition->removed = true;
            partition->open_count++;    // Keep it alive across the unlocked report below.
        }
        dmosi_mutex_unlock(g_devfs_mutex);

        if (partition == NULL)
        {
            return;
        }
        report_node_removed(partition);
        DMOD_LOG_INFO("Partition no longer available: %s\n", partition->path);
        release_driver_node_ref(partition);
    }
}

/**
 * @brief dmlist_foreach() callback pushing the path to every already-registered driver
 */
static bool notify_all_drivers_path_ready( void* data, void* user_data )
{
    notify_driver_path_ready((const char*)user_data, (driver_node_t*)data);
    return true;
}

typedef struct
{
    driver_node_t* source;
    const dmdrvi_friend_info_t* info;
    driver_node_t* only;    // Deliver to this node only (NULL: to every member of the group)
} friend_notification_t;

/**
 * @brief dmlist_foreach() callback delivering one friends notification
 */
static bool notify_friend_recipient( void* data, void* user_data )
{
    driver_node_t* recipient = (driver_node_t*)data;
    const friend_notification_t* notification = (const friend_notification_t*)user_data;
    driver_node_t* source = notification->source;

    if (notification->only != NULL && recipient != notification->only)
    {
        return true;
    }

    if (recipient == NULL || recipient->is_builtin || recipient->is_dynamic || recipient->is_partition ||
        recipient->driver_context == source->driver_context ||
        recipient->friends_group == NULL ||
        strcmp(recipient->friends_group, source->friends_group) != 0)
    {
        return true;
    }

    dmod_dmdrvi_friend_changed_t friend_changed =
        Dmod_GetDifFunction(recipient->driver, dmod_dmdrvi_friend_changed_sig);
    if (friend_changed != NULL)
    {
        friend_changed(recipient->driver_context, notification->info);
    }
    return true;
}

/**
 * @brief Notify every other configured member of a friends group about a node
 *
 * Dynamic nodes inherit their owner's group, but are not themselves callback
 * recipients: they share the same driver context and would otherwise deliver
 * the same event more than once.  The source context is skipped as well; a
 * driver already owns (and therefore knows) its own devices.
 *
 * Must be called without g_devfs_mutex held because friend_changed is driver
 * code and may call back into the filesystem.
 */
static void notify_friends_about_node_to( dmfsi_context_t mount, driver_node_t* node, dmdrvi_dev_state_t state,
                                          driver_node_t* only )
{
    if (mount == NULL || node == NULL || node->is_builtin || node->friends_group == NULL)
    {
        return;
    }

    path_t absolute_path;
    const char* node_path = NULL;
    if (mount->ready && build_absolute_path(mount->mount_path, node->path,
            absolute_path, sizeof(absolute_path)) == 0)
    {
        node_path = absolute_path;
    }

    dmdrvi_friend_info_t info = {
        .alt_name = ((node->dev_num.flags & DMDRVI_NUM_ALT_NAME) != 0 &&
                     node->dev_num.alt_name[0] != '\0') ? node->dev_num.alt_name : NULL,
        .group_name = node->friends_group,
        .friend_role = node->friend_role,
        .node_path = node_path,
        .state = state,
        .dev_num = &node->dev_num,
    };

    friend_notification_t notification = {
        .source = node,
        .info = &info,
        .only = only,
    };
    dmlist_foreach(mount->drivers, notify_friend_recipient, &notification);
}

static void notify_friends_about_node( dmfsi_context_t mount, driver_node_t* node, dmdrvi_dev_state_t state )
{
    notify_friends_about_node_to(mount, node, state, NULL);
}

typedef struct
{
    dmfsi_context_t mount;
    driver_node_t* recipient;
} friends_of_node_t;

/**
 * @brief dmlist_foreach() callback telling one node about one member of its friends group
 */
static bool notify_node_about_member( void* data, void* user_data )
{
    const friends_of_node_t* of = (const friends_of_node_t*)user_data;
    notify_friends_about_node_to(of->mount, (driver_node_t*)data, dmdrvi_dev_state_ready, of->recipient);
    return true;
}

/**
 * @brief Tell a node that was configured into an already-mounted instance about the members of its group
 *
 * notify_friends_about_node() tells the existing members about a new one, but at the initial mount every driver
 * learns about the others in notify_all_friends_ready(). A driver configured later (a mount point's cfg/drivers,
 * see devscan) would never hear of the members configured before it - the I2C bus a codec needs, for example - so
 * it gets the same notifications here.
 */
static void notify_node_about_friends( dmfsi_context_t mount, driver_node_t* node )
{
    if (mount == NULL || node == NULL || node->friends_group == NULL)
    {
        return;
    }
    friends_of_node_t of = { .mount = mount, .recipient = node };
    dmlist_foreach(mount->drivers, notify_node_about_member, &of);
}

/**
 * @brief dmlist_foreach() callback broadcasting one ready group member
 */
static bool notify_all_friends_ready( void* data, void* user_data )
{
    notify_friends_about_node((dmfsi_context_t)user_data, (driver_node_t*)data,
                              dmdrvi_dev_state_ready);
    return true;
}

/**
 * @brief Free a node and the friends metadata owned by it
 */
static void free_driver_node( driver_node_t* node )
{
    if (node == NULL)
    {
        return;
    }
    if (node->friend_role != NULL)
    {
        Dmod_Free(node->friend_role);
    }
    if (node->friends_group != NULL)
    {
        Dmod_Free(node->friends_group);
    }
    if (node->parent_path != NULL)
    {
        Dmod_Free(node->parent_path);
    }
    if (node->config_dir != NULL)
    {
        Dmod_Free(node->config_dir);
    }
    if (node->is_devkey)
    {
        volatile uint8_t* secret = node->secret;
        for (size_t i = 0; i < sizeof(node->secret); i++)
        {
            secret[i] = 0;
        }
    }
    Dmod_Free(node);
}

/**
 * @brief DIF implementation of dmfsi_mounted()
 *
 * Called by the mounter (e.g. dmvfs) once this mount is fully registered,
 * handing this mount's own absolute path directly. Caches it, marks the
 * mount ready, and flushes the path to every driver already configured
 * during _init() (which ran before this mount could be resolved). Any driver
 * registered afterwards (hot-plug, or a future runtime-added configuration)
 * is instead notified immediately at registration time - see
 * configure_pending_entry() and process_device_available().
 */
dmod_dmfsi_dif_api_declaration( 1.0, dmdevfs, void, _mounted, (dmfsi_context_t ctx, const char* mount_path) )
{
    if (dmfsi_dmdevfs_context_is_valid(ctx) == 0 || mount_path == NULL)
    {
        DMOD_LOG_ERROR("Invalid arguments in mounted\n");
        return;
    }

    dmosi_mutex_lock(g_devfs_mutex);
    strncpy(ctx->mount_path, mount_path, sizeof(ctx->mount_path));
    ctx->mount_path[sizeof(ctx->mount_path) - 1] = '\0';
    ctx->ready = true;
    dmosi_mutex_unlock(g_devfs_mutex);

    // Unlocked: notify_driver_path_ready() calls into driver code, so it
    // must not run while g_devfs_mutex is held. The list itself is not
    // mutated here, only iterated - concurrent hot-plug insertions are
    // handled by process_device_available() directly.
    dmlist_foreach(ctx->drivers, notify_all_drivers_path_ready, ctx->mount_path);

    // All absolute paths are known now. Broadcast each group member only
    // after the path_ready pass, so recipients always receive complete info.
    dmlist_foreach(ctx->drivers, notify_all_friends_ready, ctx);

    // The nodes are reported - probed, which talks to the hardware (a codec
    // answers DMDRVI_IOCTL_AUDIO_GET_INFO over its I2C bus friend) and may
    // wait - by the hot-plug worker: a file system is mounted at boot, before
    // the scheduler runs, where nothing may wait (process_mount_ready()).
    hotplug_event_t* event = Dmod_Malloc(sizeof(hotplug_event_t));
    if (event == NULL)
    {
        DMOD_LOG_ERROR("dmdevfs: out of memory - the nodes of %s are not reported\n", mount_path);
        return;
    }
    memset(event, 0, sizeof(*event));
    event->mounted = ctx;
    event->mount_generation = ctx->generation;
    dmosi_mutex_lock(g_hotplug_mutex);
    bool queued = dmlist_push_back(g_hotplug_events, event);
    dmosi_mutex_unlock(g_hotplug_mutex);
    if (!queued)
    {
        Dmod_Free(event);
        DMOD_LOG_ERROR("dmdevfs: the nodes of %s are not reported\n", mount_path);
        return;
    }
    dmosi_semaphore_post(g_hotplug_semaphore, 1);
}

/**
 * @brief Report the nodes a mount had when it became ready, then expose their
 *        partitions - the rest of dmfsi_dmdevfs_mounted(), on the hot-plug
 *        worker thread
 *
 * Every driver knows its path and its friends by now, which the class probe
 * may need (report_node_ready()). A node reported meanwhile (a hot-plug
 * event queued earlier) is left alone, its partitions too.
 */
static void process_mount_ready( dmfsi_context_t mount, uint64_t generation )
{
    dmosi_mutex_lock(g_devfs_mutex);
    bool live = dmlist_find(g_dmdevfs_mounts, mount, compare_mount_context) != NULL;
    // A stale queued pointer may equal the address of a later mount.
    live = live && mount->generation == generation;
    path_t mount_path;
    if (live)
    {
        retain_worker_mount_locked(mount);
        strncpy(mount_path, mount->mount_path, sizeof(mount_path));
        mount_path[sizeof(mount_path) - 1] = '\0';
    }
    dmosi_mutex_unlock(g_devfs_mutex);
    if (!live)
    {
        return;
    }

    // Bounded by the count taken first: scan_partitions() appends the
    // partition nodes it creates, which must not be scanned themselves.
    size_t configured = dmlist_size(mount->drivers);
    for (size_t i = 0; i < configured; i++)
    {
        driver_node_t* node = (driver_node_t*)dmlist_get(mount->drivers, i);
        dmosi_mutex_lock(g_devfs_mutex);
        bool reported = node->reported != 0;
        dmosi_mutex_unlock(g_devfs_mutex);
        if (reported)
        {
            continue;
        }
        report_node_ready(mount_path, node);
        scan_partitions(mount, mount_path, node);
    }
    release_worker_mount(mount);
}

/**
 * @brief Hot-plug worker thread entry point
 *
 * Blocks on g_hotplug_semaphore until queue_hotplug_event() (or the shutdown
 * path in dmod_deinit()) posts one, then pops the oldest entry off
 * g_hotplug_events and dispatches it to process_device_available() or
 * process_device_unavailable(). Exits when it pops the shutdown sentinel
 * (an event with context == NULL) sent by dmod_deinit().
 */
static void hotplug_worker_thread( void* arg )
{
    (void)arg;

    for (;;)
    {
        if (dmosi_semaphore_wait(g_hotplug_semaphore, 1, -1) != 0)
        {
            continue;
        }

        dmosi_mutex_lock(g_hotplug_mutex);
        hotplug_event_t* event = (hotplug_event_t*)dmlist_pop_front(g_hotplug_events);
        dmosi_mutex_unlock(g_hotplug_mutex);

        if (event == NULL)
        {
            continue;
        }
        if (event->config_dir != NULL)
        {
            process_config_dir(event->mounted, event->mount_generation, event->config_dir, event->config_add);
            Dmod_Free(event->config_dir);
            Dmod_Free(event);
            continue;
        }
        if (event->mounted != NULL)
        {
            process_mount_ready(event->mounted, event->mount_generation);
            Dmod_Free(event);
            continue;
        }
        if (event->context == NULL)
        {
            Dmod_Free(event);
            break;
        }

        if (event->available)
        {
            process_device_available(event->context, &event->dev_num);
        }
        else
        {
            process_device_unavailable(event->context, &event->dev_num);
        }

        Dmod_Free(event);
    }
}

/**
 * @brief Do the actual work for a queued dmdrvi_device_available() event
 *
 * Runs on the hot-plug worker thread, in two separately-locked steps so that
 * read_driver_node_path() - which can itself call DMOD_LOG_ERROR() on failure -
 * never runs while g_devfs_mutex is held:
 *
 *  1. Locked: look up the owning mount, reject duplicates, and copy out the
 *     (stable, pointer-only) fields needed to build the new node.
 *  2. Unlocked: allocate the node and compute its path (may log).
 *  3. Locked again: re-validate the mount is still registered - if _deinit()
 *     started unmounting, discard the new node instead. A worker reference
 *     keeps the owner, driver module and mount alive across all unlocked
 *     work until release_worker_mount(), including error exits.
 */
static void process_device_available( dmdrvi_context_t context, const dmdrvi_dev_num_t* dev_num )
{
    dmosi_mutex_lock(g_devfs_mutex);

    dmfsi_context_t mount = (dmfsi_context_t)dmlist_find(g_dmdevfs_mounts, (void*)context, compare_mount_owns_context);
    if (mount == NULL)
    {
        dmosi_mutex_unlock(g_devfs_mutex);
        DMOD_LOG_ERROR("dmdrvi_device_available: driver context not registered with any dmdevfs mount\n");
        return;
    }

    dynamic_device_lookup_t lookup = { .context = context, .dev_num = dev_num };
    if (dmlist_find(mount->drivers, &lookup, compare_dynamic_device) != NULL)
    {
        dmosi_mutex_unlock(g_devfs_mutex);
        DMOD_LOG_ERROR("dmdrvi_device_available: device already registered\n");
        return;
    }

    driver_node_t* owner = (driver_node_t*)dmlist_find(mount->drivers, (void*)context, compare_driver_context);
    if (owner == NULL || owner->is_dynamic || owner->is_partition)
    {
        // Only its hot-plugged nodes are left: the driver is being removed with
        // its configuration directory (see remove_config_dir_drivers()).
        dmosi_mutex_unlock(g_devfs_mutex);
        DMOD_LOG_ERROR("dmdrvi_device_available: the driver is being removed\n");
        return;
    }
    retain_worker_mount_locked(mount);
    dmdrvi_context_t owner_context = owner->driver_context;
    Dmod_Context_t* owner_driver = owner->driver;
    uint8_t owner_report_mask = owner->report_mask;
    bool owner_has_group = owner->friends_group != NULL;
    bool owner_has_role = owner->friend_role != NULL;
    char* owner_group = owner_has_group ? Dmod_StrDup(owner->friends_group) : NULL;
    char* owner_role = owner_has_role ? Dmod_StrDup(owner->friend_role) : NULL;

    dmosi_mutex_unlock(g_devfs_mutex);

    if ((owner_has_group && owner_group == NULL) || (owner_has_role && owner_role == NULL))
    {
        DMOD_LOG_ERROR("dmdrvi_device_available: failed to retain friends metadata\n");
        if (owner_role != NULL) Dmod_Free(owner_role);
        if (owner_group != NULL) Dmod_Free(owner_group);
        release_worker_mount(mount);
        return;
    }

    driver_node_t* new_node = Dmod_Malloc(sizeof(driver_node_t));
    if (new_node == NULL)
    {
        DMOD_LOG_ERROR("dmdrvi_device_available: failed to allocate device node\n");
        if (owner_role != NULL) Dmod_Free(owner_role);
        if (owner_group != NULL) Dmod_Free(owner_group);
        release_worker_mount(mount);
        return;
    }

    new_node->driver_context = owner_context;
    new_node->driver = owner_driver;
    new_node->dev_num = *dev_num;
    new_node->was_loaded = false;
    new_node->was_enabled = false;
    new_node->is_dynamic = true;
    new_node->is_builtin = false;
    new_node->is_devkey = false;
    new_node->secret_size = 0;
    new_node->is_partition = false;
    new_node->part_offset = 0;
    new_node->part_length = 0;
    new_node->parent_path = NULL;
    new_node->friends_group = owner_group;
    new_node->friend_role = owner_role;
    new_node->report_mask = owner_report_mask;
    new_node->reported = 0;
    new_node->open_count = 0;
    new_node->removed = false;
    new_node->config_dir = NULL;
    new_node->free_context_on_release = false;
    new_node->context_owner = NULL;

    if (read_driver_node_path(new_node, new_node->path, sizeof(new_node->path)) != 0)
    {
        DMOD_LOG_ERROR("dmdrvi_device_available: failed to compute device path\n");
        free_driver_node(new_node);
        release_worker_mount(mount);
        return;
    }

    dmosi_mutex_lock(g_devfs_mutex);
    bool mount_still_valid = dmlist_find(g_dmdevfs_mounts, mount, compare_mount_context) != NULL;
    bool inserted = mount_still_valid && dmlist_push_back(mount->drivers, new_node);
    // Captured under lock, alongside mount_still_valid: mount must not be
    // dereferenced again once we can no longer prove it is still live.
    bool mount_ready = mount_still_valid && mount->ready;
    path_t mount_path;
    if (mount_ready)
    {
        strncpy(mount_path, mount->mount_path, sizeof(mount_path));
        mount_path[sizeof(mount_path) - 1] = '\0';
    }
    dmosi_mutex_unlock(g_devfs_mutex);

    if (!mount_still_valid)
    {
        DMOD_LOG_ERROR("dmdrvi_device_available: mount was unmounted while processing event\n");
        free_driver_node(new_node);
        release_worker_mount(mount);
        return;
    }
    if (!inserted)
    {
        DMOD_LOG_ERROR("dmdrvi_device_available: failed to register device node\n");
        free_driver_node(new_node);
        release_worker_mount(mount);
        return;
    }

    // Only true for a device announced after dmdevfs itself is already
    // mounted (the normal hot-plug case) - a device announced while dmdevfs
    // is still being mounted is instead flushed by dmfsi_dmdevfs_mounted().
    if (mount_ready)
    {
        notify_driver_path_ready(mount_path, new_node);
        notify_friends_about_node(mount, new_node, dmdrvi_dev_state_ready);
        report_node_ready(mount_path, new_node);
        scan_partitions(mount, mount_path, new_node);
    }

    DMOD_LOG_INFO("Hot-plugged device now available: %s\n", new_node->path);
    release_worker_mount(mount);
}

/**
 * @brief Do the actual work for a queued dmdrvi_device_unavailable() event
 *
 * Runs on the hot-plug worker thread. See process_device_available() for the
 * locking rationale.
 */
static void process_device_unavailable( dmdrvi_context_t context, const dmdrvi_dev_num_t* dev_num )
{
    dmosi_mutex_lock(g_devfs_mutex);

    dynamic_device_lookup_t lookup = { .context = context, .dev_num = dev_num };
    dmfsi_context_t mount = (dmfsi_context_t)dmlist_find(g_dmdevfs_mounts, &lookup, compare_mount_owns_dynamic_device);
    if (mount == NULL)
    {
        dmosi_mutex_unlock(g_devfs_mutex);
        DMOD_LOG_ERROR("dmdrvi_device_unavailable: device not registered with any dmdevfs mount\n");
        return;
    }

    retain_worker_mount_locked(mount);
    driver_node_t* node = (driver_node_t*)dmlist_find(mount->drivers, &lookup, compare_dynamic_device);
    path_t removed_path;
    strncpy(removed_path, node->path, sizeof(removed_path));
    removed_path[sizeof(removed_path) - 1] = '\0';
    dmlist_remove(mount->drivers, node, compare_driver);

    /* Unpublished above (no new fopen() can find it via dmlist_find()), but
     * a handle opened before this point may still be open on it - freeing
     * unconditionally here raced that handle's own use of node->driver
     * (see find_and_ref_driver_node()/release_driver_node_ref()): a read,
     * write or close arriving after this free dereferenced memory dmdevfs
     * itself had already handed back to the allocator. Deferring the free
     * to the last matching _fclose() closes that window. */
    node->removed = true;
    node->open_count++; // Keep metadata alive across the unlocked callbacks below.

    dmosi_mutex_unlock(g_devfs_mutex);

    // Its partitions go first: whatever was started for them (automount)
    // stops before the services of the whole device.
    remove_partitions_of(mount, &lookup);

    // The node has already been unpublished, so callbacks cannot reopen it.
    // Its metadata remains valid until all callbacks (and any open handles)
    // have released it.
    notify_friends_about_node(mount, node, dmdrvi_dev_state_dead);
    report_node_removed(node);

    release_driver_node_ref(node);
    DMOD_LOG_INFO("Hot-plugged device no longer available: %s\n", removed_path);
    release_worker_mount(mount);
}

// ============================================================================
//              Configuration directories of mount points
// ============================================================================

/**
 * @brief dmlist_find() comparator matching a `char*` entry by its text
 */
static int compare_string( const void* data, const void* user_data )
{
    return strcmp((const char*)data, (const char*)user_data);
}

/**
 * @brief Free every entry of a mount's config_dirs and the list itself
 */
static void destroy_config_dirs( dmlist_context_t* config_dirs )
{
    if (config_dirs == NULL)
    {
        return;
    }

    char* mount_point = (char*)dmlist_pop_front(config_dirs);
    while (mount_point != NULL)
    {
        Dmod_Free(mount_point);
        mount_point = (char*)dmlist_pop_front(config_dirs);
    }
    dmlist_destroy(config_dirs);
}

/**
 * @brief Configure the drivers of "<mount_point>/cfg/drivers" in one dmdevfs mount
 *
 * Runs on the hot-plug worker thread, with a worker reference on @p mount. The
 * configuration is the same as the mount's own (configure_drivers()); every
 * driver configured from it remembers @p mount_point, which is what
 * remove_config_dir_drivers() removes. Nothing to do when the directory is not
 * there, is the mount's own, or is loaded already.
 */
static void add_config_dir_drivers( dmfsi_context_t mount, const char* mount_point )
{
    char config_dir[CONFIG_PATH_LENGTH];
    size_t len = strlen(mount_point);
    bool needs_separator = len > 0 && mount_point[len - 1] != '/';
    Dmod_SnPrintf(config_dir, sizeof(config_dir), "%s%s%s", mount_point, needs_separator ? "/" : "", DMDEVFS_CONFIG_DIR);

    if (compare_paths_ignore_trailing_slash(config_dir, mount->config_path) == 0 ||
        dmlist_find(mount->config_dirs, mount_point, compare_string) != NULL)
    {
        return;
    }

    void* dir = Dmod_OpenDir(config_dir);
    if (dir == NULL)
    {
        return;
    }
    Dmod_CloseDir(dir);

    char* entry = Dmod_StrDup(mount_point);
    if (entry == NULL || !dmlist_push_back(mount->config_dirs, entry))
    {
        Dmod_Free(entry);
        DMOD_LOG_ERROR("dmdevfs: out of memory - the drivers of %s are not configured\n", config_dir);
        return;
    }

    DMOD_LOG_INFO("dmdevfs: configuring the drivers of %s\n", config_dir);

    dmosi_mutex_lock(g_devfs_mutex);
    size_t first = dmlist_size(mount->drivers);
    dmosi_mutex_unlock(g_devfs_mutex);

    configure_drivers(mount, NULL, config_dir);

    // The drivers it appended - the partitions and devices they brought share
    // their context and go with them.
    dmosi_mutex_lock(g_devfs_mutex);
    size_t count = dmlist_size(mount->drivers);
    for (size_t i = first; i < count; i++)
    {
        driver_node_t* node = (driver_node_t*)dmlist_get(mount->drivers, i);
        if (!node->is_dynamic && !node->is_partition && !node->is_builtin && node->config_dir == NULL)
        {
            node->config_dir = Dmod_StrDup(mount_point);
        }
    }
    dmosi_mutex_unlock(g_devfs_mutex);
}

/**
 * @brief Find the node of @p mount that remove_config_dir_drivers() takes out next, and take it out
 *
 * Searched backwards, so what was added last goes first. Unpublished under the
 * lock - no fopen() finds it anymore - and kept alive by a reference of the caller.
 *
 * @param owner NULL: the last driver configured from @p mount_point's directory;
 *              otherwise: the last partition or hot-plugged node sharing @p owner's
 *              context, which then holds a reference on @p owner until it is freed.
 */
static driver_node_t* take_config_dir_node( dmfsi_context_t mount, const char* mount_point, driver_node_t* owner )
{
    dmosi_mutex_lock(g_devfs_mutex);
    driver_node_t* found = NULL;
    for (size_t i = dmlist_size(mount->drivers); i-- > 0 && found == NULL; )
    {
        driver_node_t* node = (driver_node_t*)dmlist_get(mount->drivers, i);
        bool match = (owner == NULL)
            ? (!node->is_dynamic && !node->is_partition && !node->is_builtin &&
               node->config_dir != NULL && strcmp(node->config_dir, mount_point) == 0)
            : ((node->is_dynamic || node->is_partition) && node->driver_context == owner->driver_context);
        found = match ? node : NULL;
    }
    if (found != NULL)
    {
        dmlist_remove(mount->drivers, found, compare_driver);
        found->removed = true;
        found->open_count++;
        if (owner != NULL)
        {
            found->context_owner = owner;
            owner->open_count++;
        }
    }
    dmosi_mutex_unlock(g_devfs_mutex);
    return found;
}

/**
 * @brief Remove the drivers configured from "<mount_point>/cfg/drivers" from one dmdevfs mount
 *
 * Runs on the hot-plug worker thread, with a worker reference on @p mount. For
 * every such driver, the last configured first: its partitions and hot-plugged
 * devices, then its own node, each reported removed (the services started for
 * it stop) like a device that went away (see process_device_unavailable()).
 * dmdrvi_free() and the release of the module wait for the last reference to
 * any of these nodes (see release_driver_node_ref()).
 */
static void remove_config_dir_drivers( dmfsi_context_t mount, const char* mount_point )
{
    char* entry = (char*)dmlist_find(mount->config_dirs, mount_point, compare_string);
    if (entry == NULL)
    {
        return;
    }

    DMOD_LOG_INFO("dmdevfs: removing the drivers of %s\n", mount_point);

    driver_node_t* owner;
    while ((owner = take_config_dir_node(mount, mount_point, NULL)) != NULL)
    {
        driver_node_t* node;
        while ((node = take_config_dir_node(mount, mount_point, owner)) != NULL)
        {
            if (node->is_dynamic)
            {
                notify_friends_about_node(mount, node, dmdrvi_dev_state_dead);
            }
            report_node_removed(node);
            DMOD_LOG_INFO("Device no longer available: %s\n", node->path);
            release_driver_node_ref(node);
        }

        notify_friends_about_node(mount, owner, dmdrvi_dev_state_dead);
        report_node_removed(owner);
        DMOD_LOG_INFO("Driver of %s removed: %s\n", mount_point, owner->path);

        dmosi_mutex_lock(g_devfs_mutex);
        owner->free_context_on_release = true;
        dmosi_mutex_unlock(g_devfs_mutex);
        release_driver_node_ref(owner);
    }

    dmlist_remove(mount->config_dirs, entry, compare_string);
    Dmod_Free(entry);
}

/**
 * @brief Load or unload the configuration directory of a mount point in one dmdevfs mount
 *
 * The queued half of DMDEVFS_IOCTL_ADD_CONFIG_DIR/_REMOVE_CONFIG_DIR, on the hot-plug worker thread.
 */
static void process_config_dir( dmfsi_context_t mount, uint64_t generation, const char* mount_point, bool add )
{
    dmosi_mutex_lock(g_devfs_mutex);
    bool live = dmlist_find(g_dmdevfs_mounts, mount, compare_mount_context) != NULL;
    // A stale queued pointer may equal the address of a later mount.
    live = live && mount->generation == generation;
    if (live)
    {
        // Driver code runs without g_devfs_mutex below.
        retain_worker_mount_locked(mount);
    }
    dmosi_mutex_unlock(g_devfs_mutex);
    if (!live)
    {
        return;
    }

    if (add)
    {
        add_config_dir_drivers(mount, mount_point);
    }
    else
    {
        remove_config_dir_drivers(mount, mount_point);
    }
    release_worker_mount(mount);
}

/**
 * @brief Queue the loading/unloading of a mount point's configuration directory for the hot-plug worker
 */
static int queue_config_dir_event( dmfsi_context_t mount, const char* mount_point, bool add )
{
    if (mount_point == NULL || mount_point[0] == '\0')
    {
        return -EINVAL;
    }
    if (g_hotplug_events == NULL)
    {
        return -ENODEV;
    }

    hotplug_event_t* event = Dmod_Malloc(sizeof(hotplug_event_t));
    if (event == NULL)
    {
        return -ENOMEM;
    }
    memset(event, 0, sizeof(*event));
    event->mounted = mount;
    event->mount_generation = mount->generation;
    event->config_dir = Dmod_StrDup(mount_point);
    event->config_add = add;
    if (event->config_dir == NULL)
    {
        Dmod_Free(event);
        return -ENOMEM;
    }

    dmosi_mutex_lock(g_hotplug_mutex);
    bool queued = dmlist_push_back(g_hotplug_events, event);
    dmosi_mutex_unlock(g_hotplug_mutex);
    if (!queued)
    {
        Dmod_Free(event->config_dir);
        Dmod_Free(event);
        return -ENOMEM;
    }

    dmosi_semaphore_post(g_hotplug_semaphore, 1);
    return 0;
}
