/* SPDX-License-Identifier: MIT
 *
 * wtwm is built on wlroots' public 0.18+ scene and xdg-shell APIs. The
 * small compositor core follows the same event-driven shape as wlroots/tinywl,
 * with server-side decorations and twm actions kept in this project.
 */
#define _POSIX_C_SOURCE 200809L
#define WLR_USE_UNSTABLE

#include "wtwm/config.h"
#include "wtwm/bindings.h"
#include "wtwm/actions.h"
#include "wtwm/command.h"
#include "wtwm/color.h"
#include "wtwm/focus_stack.h"
#include "wtwm/geometry.h"
#include "hardening.h"
#include "wtwm/icon_layout.h"
#include "wtwm/icon_manager.h"
#include "wtwm/input_hotplug.h"
#include "wtwm/interaction.h"
#include "wtwm/output_order.h"
#include "wtwm/output_restore.h"
#include "wtwm/placement.h"
#include "wtwm/session_state.h"
#include "wtwm/visual.h"
#include "text.h"
#ifdef WTWM_TEST_CONTROL
#include "test_control.h"
#endif

#include <errno.h>
#include <ctype.h>
#include <fcntl.h>
#include <getopt.h>
#include <inttypes.h>
#include <limits.h>
#ifdef __linux__
#include <linux/input-event-codes.h>
#else
#define BTN_MOUSE 0x110
#define BTN_LEFT 0x110
#define BTN_RIGHT 0x111
#define BTN_MIDDLE 0x112
#endif
#include <signal.h>
#include <stdbool.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <wayland-server-core.h>
#include <wlr/backend.h>
#include <wlr/backend/session.h>
#include <wlr/interfaces/wlr_keyboard.h>
#ifdef WTWM_TEST_CONTROL
#include <drm_fourcc.h>
#include <fontconfig/fontconfig.h>
#include <pango/pangocairo.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <wlr/backend/headless.h>
#include <wlr/interfaces/wlr_pointer.h>
#include <wlr/types/wlr_buffer.h>
#endif
#include <wlr/render/allocator.h>
#include <wlr/render/wlr_renderer.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_cursor.h>
#include <wlr/types/wlr_data_device.h>
#include <wlr/types/wlr_input_device.h>
#include <wlr/types/wlr_keyboard.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_pointer.h>
#include <wlr/types/wlr_primary_selection.h>
#include <wlr/types/wlr_primary_selection_v1.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/types/wlr_subcompositor.h>
#include <wlr/types/wlr_xcursor_manager.h>
#include <wlr/types/wlr_xdg_decoration_v1.h>
#include <wlr/types/wlr_xdg_shell.h>
#include <wlr/util/log.h>
#include <wlr/version.h>
#include <wlr/xwayland/xwayland.h>
#include <xcb/xcb.h>
#include <xkbcommon/xkbcommon.h>
#if WLR_VERSION_MAJOR == 0 && WLR_VERSION_MINOR < 18
#error "wtwm requires wlroots 0.18 or newer"
#endif

static void wtwm_xdg_surface_get_geometry(struct wlr_xdg_surface *surface,
		struct wlr_box *geometry) {
#if WLR_VERSION_MAJOR > 0 || WLR_VERSION_MINOR >= 19
	*geometry = surface->geometry;
#else
	wlr_xdg_surface_get_geometry(surface, geometry);
#endif
}

static bool wtwm_xwayland_override_redirect_wants_focus(
		const struct wlr_xwayland_surface *surface) {
#if WLR_VERSION_MAJOR > 0 || WLR_VERSION_MINOR >= 19
	return wlr_xwayland_surface_override_redirect_wants_focus(surface);
#else
	return wlr_xwayland_or_surface_wants_focus(surface);
#endif
}

#define WTWM_SESSION_SIGNAL_COUNT 4u

enum cursor_mode { CURSOR_PASSTHROUGH, CURSOR_MOVE, CURSOR_RESIZE };

enum interaction_intent {
	INTERACTION_DRAG,
	INTERACTION_MENU_POSITION,
	INTERACTION_INITIAL_POSITION,
	INTERACTION_INITIAL_CONFIRM,
	INTERACTION_INITIAL_RESIZE,
};

struct server;
struct output;
#ifdef WTWM_TEST_CONTROL
struct test_input_device;
#endif

struct cut_buffer_source {
	struct wlr_data_source source;
	struct server *server;
	char *bytes;
	size_t length;
};

#ifdef WTWM_TEST_CONTROL
enum {
	TEST_TRACE_INITIAL_CAPACITY = 64,
	TEST_TRACE_MAX_EVENTS = 4096,
	TEST_TRACE_IDENTITY_MAX = 256,
};

struct test_trace_event {
	uint64_t sequence;
	uint64_t window_id;
	char event[16];
	char context[16];
	char type[8];
	char title[TEST_TRACE_IDENTITY_MAX];
	char app_id[TEST_TRACE_IDENTITY_MAX];
	char instance[TEST_TRACE_IDENTITY_MAX];
	char class_name[TEST_TRACE_IDENTITY_MAX];
	char icon_name[TEST_TRACE_IDENTITY_MAX];
	int client_x;
	int client_y;
	int client_width;
	int client_height;
	int frame_x;
	int frame_y;
	int frame_width;
	int frame_height;
	int outer_width;
	int outer_height;
	int border_width;
	int title_bar_height;
	int title_height;
	int content_x;
	int content_y;
	int stack;
	char placement[12];
	bool mapped;
	bool iconified;
	bool focused;
	bool active;
};

struct test_control {
	struct server *server;
	char path[sizeof(((struct sockaddr_un *)0)->sun_path)];
	int listen_fd;
	int client_fd;
	struct wl_event_source *listen_source;
	struct wl_event_source *client_source;
	char input[4096];
	size_t input_length;
	struct wl_list input_devices;
	struct test_input_device *legacy_keyboard;
	struct test_input_device *legacy_pointer;
	bool clearing_inputs;
	unsigned animation_ms;
	uint32_t input_time_ms;
	struct test_trace_event *trace_events;
	size_t trace_event_count;
	size_t trace_event_capacity;
	uint64_t trace_next_sequence;
	uint64_t trace_next_window_id;
	uint64_t trace_dropped;
};
#endif

struct toplevel {
	struct wl_list link;
	struct wl_list xwayland_link;
	struct server *server;
	struct wlr_xdg_toplevel *xdg;
	struct wlr_xwayland_surface *xwayland;
	struct wlr_scene_tree *tree;
	struct wlr_scene_tree *content;
	struct wlr_scene_rect *frame;
	struct wlr_scene_buffer *frame_pattern;
	struct wlr_scene_tree *title_tree;
	struct wlr_scene_rect *title;
	struct wlr_scene_buffer *focus_mark;
	struct title_button_view *title_buttons;
	size_t title_button_count;
	struct wlr_scene_buffer *title_text;
	struct wlr_scene_tree *icon_tree;
	struct wlr_scene_rect *icon_border;
	struct wlr_scene_rect *icon_background;
	struct wlr_scene_buffer *icon_bitmap;
	struct wlr_scene_buffer *icon_text;
	int icon_x;
	int icon_y;
	int icon_width;
	int icon_height;
	int title_text_height;
	int title_text_width;
	int title_font_ascent;
	int width;
	int height;
	int border_width;
	int original_client_border;
	bool border_initialized;
	int title_bar_height;
	int title_height;
	int frame_x;
	int frame_y;
	bool frame_positioned;
	uint16_t pending_configure_mask;
	bool mapped;
	bool placed;
	bool placement_pending;
	bool placement_waiting_output;
	bool placement_initial_rules;
	bool placement_start_iconified;
	bool restoration_pending;
	bool restoration_frame_visible;
	bool restoration_icon_visible;
	uint64_t placement_order;
	struct wtwm_placement_area placement_area;
	struct output *placement_output;
	bool iconified;
	bool decorated;
	bool associated;
	bool rules_initialized;
	bool xwayland_map_requested;
	bool xwayland_was_associated;
	bool xwayland_was_mapped;
	bool start_iconified_match;
	bool auto_raise;
	bool iconify_by_unmapping;
	bool icon_region_allocated;
	bool icon_moved;
	bool session_restored;
	bool session_focus;
	bool session_stack_applied;
	uint32_t session_stack_rank;
	uint64_t icon_identity;
	uint64_t icon_manager_identity;
	char *xwayland_direct_name;
	char *xwayland_direct_instance;
	char *xwayland_direct_class;
	struct wlr_buffer *icon_manager_text_buffer;
	char *icon_manager_text_label;
	char *icon_manager_text_font;
	float icon_manager_text_color[4];
	int icon_manager_text_width;
	int icon_manager_text_height;
	struct wlr_buffer *icon_manager_marker_buffer;
	float icon_manager_marker_color[4];
	int icon_manager_marker_size;
	char icon_source[16];
	struct wtwm_zoom_state zoom;
	enum wtwm_placement_kind placement_kind;
	char *icon_name;
	uint32_t net_wm_icon_width;
	uint32_t net_wm_icon_height;
	uint32_t net_wm_icon_count;
	uint32_t net_wm_icon_checksum;
	bool net_wm_icon_truncated;
	uint32_t *net_wm_icon_pixels;
	unsigned char *wm_hints_icon_bits;
	unsigned int wm_hints_icon_width;
	unsigned int wm_hints_icon_height;
	unsigned int wm_hints_icon_window_width;
	unsigned int wm_hints_icon_window_height;
	xcb_window_t *colormap_windows;
	xcb_colormap_t *colormaps;
	size_t colormap_count;
	size_t colormap_rotation;
	struct wl_event_source *xwayland_sync_idle;
	struct wl_event_source *xwayland_map_retry;
#ifdef WTWM_TEST_CONTROL
	uint64_t test_id;
	char test_title[TEST_TRACE_IDENTITY_MAX];
	char test_app_id[TEST_TRACE_IDENTITY_MAX];
	char test_instance[TEST_TRACE_IDENTITY_MAX];
	char test_class_name[TEST_TRACE_IDENTITY_MAX];
	char test_icon_name[TEST_TRACE_IDENTITY_MAX];
#endif
	struct wl_listener map;
	struct wl_listener unmap;
	struct wl_listener commit;
	struct wl_listener destroy;
	struct wl_listener request_move;
	struct wl_listener request_resize;
	struct wl_listener request_show_window_menu;
	struct wl_listener request_maximize;
	struct wl_listener request_fullscreen;
	struct wl_listener request_minimize;
	struct wl_listener set_title;
	struct wl_listener set_app_id;
	struct wl_listener associate;
	struct wl_listener dissociate;
	struct wl_listener request_configure;
	struct wl_listener set_class;
	struct wl_listener set_parent;
	struct wl_listener set_hints;
	struct wl_listener set_override_redirect;
	struct wl_listener set_geometry;
};

struct title_button_view {
	struct wlr_scene_rect *border;
	struct wlr_scene_rect *background;
	struct wlr_scene_buffer *bitmap_node;
	struct wtwm_action action;
	char bitmap[WTWM_NAME_MAX];
	bool right_side;
};

struct popup {
	struct wl_list link;
	struct server *server;
	struct wlr_xdg_popup *xdg;
	struct wlr_scene_tree *tree;
	struct toplevel *root;
	unsigned depth;
	bool mapped;
	struct wl_listener map;
	struct wl_listener unmap;
	struct wl_listener commit;
	struct wl_listener reposition;
	struct wl_listener destroy;
	struct wl_listener scene_destroy;
};

struct keyboard {
	struct wl_list link;
	struct server *server;
	struct wlr_keyboard *wlr;
	struct wl_listener modifiers;
	struct wl_listener key;
	struct wl_listener destroy;
	uint64_t input_ordinal;
};

struct pointer {
	struct wl_list link;
	struct server *server;
	struct wlr_pointer *wlr;
	struct wl_listener destroy;
	uint64_t input_ordinal;
};

#ifdef WTWM_TEST_CONTROL
struct test_input_device {
	struct wl_list link;
	struct test_control *control;
	char name[WTWM_INPUT_NAME_MAX];
	enum wtwm_input_device_type type;
	bool initialized;
	union {
		struct wlr_keyboard keyboard;
		struct wlr_pointer pointer;
	} wlr;
};
#endif

struct output {
	struct wl_list link;
	struct server *server;
	struct wlr_output *wlr;
	struct wlr_scene_output *scene_output;
	struct wl_listener scene_output_destroy;
	struct wtwm_output_identity identity;
	struct wlr_scene_rect *background;
	bool in_layout;
	bool layout_position_known;
	bool layout_auto;
	int layout_x;
	int layout_y;
	struct wl_listener background_destroy;
	struct wl_listener frame;
	struct wl_listener request_state;
	struct wl_listener destroy;
};

struct decoration {
	struct wlr_xdg_toplevel_decoration_v1 *wlr;
	struct wl_listener request_mode;
	struct wl_listener commit;
	struct wl_listener destroy;
	bool waiting_for_initial_commit;
};

struct menu_view {
	struct menu_view *parent;
	struct wlr_scene_tree *tree;
	struct menu_row_view *rows;
	size_t row_count;
	const struct wtwm_menu *definition;
	struct toplevel *target;
	int x;
	int y;
	int width;
	int height;
	int row_height;
	int selected;
	struct wtwm_placement_area output_area;
	struct output *output;
};

struct menu_row_view {
	struct wlr_scene_rect *normal_background;
	struct wlr_scene_rect *highlight_background;
	struct wlr_scene_buffer *normal_text;
	struct wlr_scene_buffer *highlight_text;
	struct wlr_scene_buffer *pull_normal;
	struct wlr_scene_buffer *pull_highlight;
	struct wlr_scene_rect *separator_top;
	struct wlr_scene_rect *separator_bottom;
};

struct menu_row_palette {
	struct wtwm_color foreground;
	struct wtwm_color background;
	struct wtwm_color highlight_foreground;
	struct wtwm_color highlight_background;
	bool user_colors;
};

struct icon_manager_view {
	uint64_t identity;
	struct wlr_scene_tree *tree;
	int x;
	int y;
	int width;
	int height;
	int row_height;
};

struct icon_animation {
	struct wlr_scene_tree *tree;
	struct wlr_scene_rect *top;
	struct wlr_scene_rect *bottom;
	struct wlr_scene_rect *left;
	struct wlr_scene_rect *right;
	struct wl_event_source *timer;
	struct wtwm_interaction_box from;
	struct wtwm_interaction_box to;
	unsigned step;
	unsigned steps;
	unsigned interval_ms;
};

struct interaction_session {
	struct wtwm_interaction_box original;
	struct wtwm_interaction_box preview;
	struct wlr_scene_tree *outline;
	struct wlr_scene_rect *outline_lines[WTWM_VISUAL_OUTLINE_MAX_LINES];
	uint32_t resize_edges;
	enum wtwm_constrained_axis constrained_axis;
	double pointer_start_x;
	double pointer_start_y;
	double grab_x;
	double grab_y;
	double resize_offset_x;
	double resize_offset_y;
	enum interaction_intent intent;
	uint32_t confirming_button;
	uint32_t required_button;
	bool required_button_valid;
	bool force_move;
	bool opaque_move;
	bool constrained_move;
	bool started;
	bool moved;
	bool raised;
	bool icon_move;
	bool output_area_valid;
	struct wtwm_placement_area output_area;
	struct output *output;
};

struct action_frame {
	const struct wtwm_action *actions;
	size_t count;
	size_t next;
};

struct action_continuation {
	struct action_frame frames[9];
	size_t frame_count;
	struct toplevel *toplevel;
	uint32_t context;
	bool from_key;
	bool active;
};

struct restoration_output_snapshot {
	struct wtwm_output_identity *identities;
	struct wtwm_output_restore_output *outputs;
	size_t count;
};

struct restoration_transaction {
	struct restoration_output_snapshot before;
	struct wtwm_output_restore_client *clients;
	struct toplevel **toplevels;
	size_t client_count;
	bool prepared;
	bool pending_only;
};

struct server {
	struct wtwm_config config;
	enum wtwm_color_mode color_mode;
	struct wl_display *display;
	struct wl_event_source *session_signals[WTWM_SESSION_SIGNAL_COUNT];
	struct wl_event_source *diagnostic_signal;
	const char *diagnostic_dump_path;
	struct wlr_backend *backend;
	struct wlr_session *session;
	struct wlr_renderer *renderer;
	struct wlr_allocator *allocator;
	struct wlr_compositor *compositor;
	struct wlr_scene *scene;
	struct wlr_scene_tree *view_tree;
	struct wlr_scene_tree *overlay_tree;
	struct wlr_scene_tree *menu_tree;
	struct wlr_scene_tree *icon_manager_tree;
	struct wlr_scene_output_layout *scene_layout;
	struct wlr_output_layout *output_layout;
	struct wl_list outputs;
	struct wl_listener output_layout_change;
	unsigned topology_mutation_depth;
	bool topology_refresh_pending;
	bool shutting_down;
	uint64_t topology_epoch;
	struct restoration_transaction restoration;
	struct restoration_output_snapshot restoration_pending_source;
	uint64_t next_output_announcement_ordinal;
	bool output_announcement_ordinal_exhausted;
	struct wl_listener new_output;
	struct wlr_xdg_shell *xdg_shell;
	struct wl_listener new_toplevel;
	struct wl_listener new_popup;
	struct wlr_xdg_decoration_manager_v1 *decoration_manager;
	struct wl_listener new_decoration;
	struct wl_list toplevels;
	struct wl_list xwayland_views;
	struct wl_list popups;
	unsigned placement_index;
	uint64_t placement_order_next;
	struct wtwm_random_placement random_placement;
	struct menu_view menu;
	struct wtwm_icon_layout *icon_layout;
	struct wtwm_icon_manager_state icon_managers;
	struct icon_manager_view icon_manager_views[WTWM_ICON_MANAGER_MAX_MANAGERS];
	size_t icon_manager_view_count;
	struct icon_animation icon_animation;
	uint64_t next_icon_identity;
	struct wtwm_menu windows_menu;
	struct toplevel **windows_menu_targets;
	struct wlr_cursor *cursor;
	struct wlr_xcursor_manager *cursor_manager;
	struct wlr_buffer *configured_cursor_buffer;
	char cursor_role[16];
	struct wl_listener cursor_motion;
	struct wl_listener cursor_motion_absolute;
	struct wl_listener cursor_button;
	struct wl_listener cursor_axis;
	struct wl_listener cursor_frame;
	struct wlr_seat *seat;
	struct wlr_keyboard aggregate_keyboard;
	bool aggregate_keyboard_initialized;
	struct wtwm_input_hotplug_state input;
	struct wtwm_input_hotplug_plan *input_plan;
	struct wl_listener new_input;
	struct wl_listener request_cursor;
	struct wl_listener request_selection;
	struct wl_listener request_primary_selection;
	struct wl_listener request_start_drag;
	struct wl_list keyboards;
	struct wl_list pointers;
	struct wlr_xwayland *xwayland;
	xcb_connection_t *xwayland_text_connection;
	struct wl_listener xwayland_ready;
	struct wl_listener xwayland_new_surface;
	const char *startup_command;
	struct wl_event_source *startup_idle;
	struct wl_event_source *xwayland_wake_idle;
	xcb_atom_t atom_wm_protocols;
	xcb_atom_t atom_wm_take_focus;
	xcb_atom_t atom_wm_delete_window;
	xcb_atom_t atom_wm_save_yourself;
	xcb_atom_t atom_cut_buffer0;
	xcb_atom_t atom_wm_normal_hints;
	xcb_atom_t atom_wm_transient_for;
	xcb_atom_t atom_wm_icon_name;
	xcb_atom_t atom_net_wm_icon;
	xcb_atom_t atom_wm_colormap_windows;
	char *cut_buffer_bytes;
	size_t cut_buffer_length;
	struct cut_buffer_source *cut_buffer_source;
	char *previous_display;
	bool had_previous_display;
	bool xwayland_display_exported;
	enum cursor_mode cursor_mode;
	struct toplevel *grabbed;
	struct interaction_session interaction;
	struct action_continuation continuation;
	struct wtwm_action deferred_root_action;
	bool deferred_root_action_active;
	uint32_t current_input_time_ms;
	uint32_t last_move_time_ms;
	bool last_interaction_moved;
	bool action_from_key;
	uint32_t dispatch_pointer_button;
	bool dispatch_pointer_button_valid;
	uint64_t frame_sequence;
	struct toplevel *focus;
	struct toplevel *xwayland_input_focus;
	struct toplevel *pointer_toplevel;
	uint32_t pointer_context;
	uint64_t icon_manager_down_identity;
	bool focus_root;
	const char *program_name;
	const char *config_path;
	char *adopted_config_path;
	struct wtwm_screen_warp_state screen_warp;
	struct output *screen_warp_previous_output;
	struct toplevel *ring_leader;
	struct wl_event_source *restart_idle;
	char *restart_config_path;
	bool restart_adopt_config_path;
	char *session_state_path;
	struct wtwm_session_state session_state;
#ifdef WTWM_TEST_CONTROL
	struct test_control test_control;
#endif
};

static void new_xwayland_surface(struct wl_listener *listener, void *data);
static bool spawn_command(const char *command);
static bool publish_activation_environment(const struct server *server);
#if WLR_VERSION_MAJOR > 0 || WLR_VERSION_MINOR >= 19
static bool xwayland_user_event(struct wlr_xwayland *xwayland,
	xcb_generic_event_t *event);
#else
static int xwayland_user_event(struct wlr_xwm *xwm, xcb_generic_event_t *event);
#endif
static void resume_action_continuation(struct server *server);
static void process_cursor_motion(struct server *server, uint32_t time_msec);
static void refresh_pointer_after_restart(struct server *server);
static void suspend_toplevel(struct toplevel *toplevel, bool suspended);
static void clear_keyboard_focus(struct server *server);
#if WLR_VERSION_MAJOR > 0 || WLR_VERSION_MINOR >= 19
static void wake_xwayland_event_source(struct server *server,
		xcb_connection_t *connection);
#endif
static void set_xwayland_input_focus(struct server *server,
	struct toplevel *toplevel);
static struct toplevel *xwayland_toplevel_for_window(struct server *server,
	xcb_window_t window);
static void finish_initial_placement(struct server *server);
static void cancel_initial_placement(struct toplevel *toplevel);
static void start_next_initial_placement(struct server *server);
static void update_title_text(struct toplevel *toplevel);
static void update_decoration(struct toplevel *toplevel);
static void refresh_icon_managers(struct server *server);
static bool output_area_for_point(struct server *server, int x, int y,
	struct wtwm_placement_area *area);
static bool output_area_for_outer(struct server *server, int x, int y,
	int width, int height, struct wtwm_placement_area *area);
static bool output_area_for_toplevel(struct toplevel *toplevel, bool icon,
	struct wtwm_placement_area *area);
static bool output_selection_for_point(struct server *server, int x, int y,
	struct wtwm_placement_area *area, struct output **output);
static bool output_selection_for_outer(struct server *server, int x, int y,
	int width, int height, struct wtwm_placement_area *area,
	struct output **output);
static bool output_selection_for_toplevel(struct toplevel *toplevel, bool icon,
	struct wtwm_placement_area *area, struct output **output);
static void resume_output_waiting_toplevels(struct server *server);
static void sync_icon_manager_toplevel(struct toplevel *toplevel);
static void rebuild_icon_layout(struct server *server);
static void finish_icon_animation(struct server *server);
static void manage_bufferless_start_iconified(struct toplevel *toplevel);
static bool icon_selector_matches(const struct wtwm_client_identity *identity,
	const char *selector, unsigned int pass);
static bool store_cut_buffer(struct server *server, const char *bytes,
	size_t length);
static struct server *xwayland_event_server;

static xcb_connection_t *xwayland_connection(struct server *server) {
	if (server == NULL || server->xwayland == NULL) return NULL;
	xcb_connection_t *connection = wlr_xwayland_get_xwm_connection(server->xwayland);
#if WLR_VERSION_MAJOR > 0 || WLR_VERSION_MINOR >= 19
	/* Our XWM reads and writes also run outside wlroots' X event handler.
	 * Both replies and flushes may queue incoming events in libxcb, leaving
	 * no readable fd for wlroots >= 0.19. Wake it after this dispatch. */
	wake_xwayland_event_source(server, connection);
#endif
	return connection;
}

static xcb_atom_t xwayland_atom(xcb_connection_t *connection, const char *name) {
	xcb_intern_atom_cookie_t cookie = xcb_intern_atom(
		connection, false, (uint16_t)strlen(name), name);
	xcb_intern_atom_reply_t *reply = xcb_intern_atom_reply(connection, cookie, NULL);
	if (reply == NULL) return XCB_ATOM_NONE;
	xcb_atom_t atom = reply->atom;
	free(reply);
	return atom;
}

static void xwayland_startup_idle(void *data) {
	struct server *server = data;
	server->startup_idle = NULL;
	const char *startup = server->startup_command;
	server->startup_command = NULL;
	if (startup != NULL) spawn_command(startup);
}

static void xwayland_ready(struct wl_listener *listener, void *data) {
	struct server *server = wl_container_of(listener, server, xwayland_ready);
	(void)data;
	xcb_connection_t *connection = xwayland_connection(server);
	if (connection != NULL) {
		server->xwayland_text_connection = xcb_connect(
			server->xwayland->display_name, NULL);
		if (server->xwayland_text_connection != NULL &&
				xcb_connection_has_error(server->xwayland_text_connection) == 0) {
			wtwm_text_set_x11_connection(server->xwayland_text_connection);
		} else {
			wlr_log(WLR_ERROR, "%s",
				"failed to open the isolated X11 text-rendering connection");
			if (server->xwayland_text_connection != NULL)
				xcb_disconnect(server->xwayland_text_connection);
			server->xwayland_text_connection = NULL;
		}
		server->atom_wm_protocols = xwayland_atom(connection, "WM_PROTOCOLS");
		server->atom_wm_take_focus = xwayland_atom(connection, "WM_TAKE_FOCUS");
		server->atom_wm_delete_window = xwayland_atom(connection, "WM_DELETE_WINDOW");
		server->atom_wm_save_yourself = xwayland_atom(connection,
			"WM_SAVE_YOURSELF");
		server->atom_cut_buffer0 = xwayland_atom(connection, "CUT_BUFFER0");
		server->atom_wm_normal_hints = xwayland_atom(connection, "WM_NORMAL_HINTS");
		server->atom_wm_transient_for = xwayland_atom(connection, "WM_TRANSIENT_FOR");
		server->atom_wm_icon_name = xwayland_atom(connection, "WM_ICON_NAME");
		server->atom_net_wm_icon = xwayland_atom(connection, "_NET_WM_ICON");
		server->atom_wm_colormap_windows = xwayland_atom(connection,
			"WM_COLORMAP_WINDOWS");
		if (server->cut_buffer_length > 0 &&
				!store_cut_buffer(server, server->cut_buffer_bytes,
					server->cut_buffer_length)) {
			wlr_log(WLR_DEBUG, "%s",
				"failed to mirror persistent cut buffer to Xwayland");
		}
		set_xwayland_input_focus(server, NULL);
		struct toplevel *toplevel;
		wl_list_for_each(toplevel, &server->toplevels, link) {
			update_title_text(toplevel);
			update_decoration(toplevel);
		}
	}
	wlr_log(WLR_INFO, "Xwayland ready on DISPLAY=%s", server->xwayland->display_name);
	if (server->startup_command != NULL) {
		server->startup_idle = wl_event_loop_add_idle(
			wl_display_get_event_loop(server->display),
			xwayland_startup_idle, server);
		if (server->startup_idle == NULL) xwayland_startup_idle(server);
	}
}

static void xwayland_finish(struct server *server) {
	if (server->startup_idle != NULL) {
		wl_event_source_remove(server->startup_idle);
		server->startup_idle = NULL;
	}
	wtwm_text_set_x11_connection(NULL);
	if (server->xwayland_text_connection != NULL) {
		xcb_disconnect(server->xwayland_text_connection);
		server->xwayland_text_connection = NULL;
	}
	if (server->xwayland != NULL) {
		wl_list_remove(&server->xwayland_ready.link);
		wl_list_remove(&server->xwayland_new_surface.link);
		wlr_xwayland_destroy(server->xwayland);
		server->xwayland = NULL;
		if (xwayland_event_server == server) xwayland_event_server = NULL;
	}
	/* Surface destruction can schedule a final focus-change wake. */
	if (server->xwayland_wake_idle != NULL) {
		wl_event_source_remove(server->xwayland_wake_idle);
		server->xwayland_wake_idle = NULL;
	}
	server->startup_command = NULL;
	if (server->xwayland_display_exported) {
		if (server->had_previous_display)
			(void)setenv("DISPLAY", server->previous_display, true);
		else
			(void)unsetenv("DISPLAY");
		server->xwayland_display_exported = false;
	}
	free(server->previous_display);
	server->previous_display = NULL;
}

static bool xwayland_start(struct server *server) {
	const char *xwayland_override = getenv("WLR_XWAYLAND");
	if (xwayland_override != NULL && strchr(xwayland_override, '/') != NULL &&
			access(xwayland_override, X_OK) < 0) {
		wlr_log(WLR_ERROR, "Xwayland executable %s is unavailable: %s",
			xwayland_override, strerror(errno));
		return false;
	}
	/* Keep the no-command case lazy. With -s, start Xwayland eagerly and run
	 * the command on the next idle cycle after readiness so early X11 requests
	 * cannot race wlroots installing its XWM event selection. */
	server->xwayland = wlr_xwayland_create(server->display, server->compositor,
		server->startup_command == NULL);
	if (server->xwayland == NULL) {
		wlr_log(WLR_ERROR, "%s", "Xwayland setup failed; continuing without X11 support");
		return false;
	}
	server->xwayland_ready.notify = xwayland_ready;
	wl_signal_add(&server->xwayland->events.ready, &server->xwayland_ready);
	server->xwayland_new_surface.notify = new_xwayland_surface;
	wl_signal_add(&server->xwayland->events.new_surface,
		&server->xwayland_new_surface);
	server->xwayland->data = server;
	server->xwayland->user_event_handler = xwayland_user_event;
	xwayland_event_server = server;
	wlr_xwayland_set_seat(server->xwayland, server->seat);

	const char *previous_display = getenv("DISPLAY");
	server->had_previous_display = previous_display != NULL;
	if (server->had_previous_display) {
		server->previous_display = strdup(previous_display);
		if (server->previous_display == NULL) {
			wlr_log(WLR_ERROR, "%s", "failed to preserve DISPLAY for Xwayland");
			xwayland_finish(server);
			return false;
		}
	}
	if (setenv("DISPLAY", server->xwayland->display_name, true) < 0) {
		wlr_log(WLR_ERROR, "failed to export Xwayland DISPLAY: %s", strerror(errno));
		xwayland_finish(server);
		return false;
	}
	server->xwayland_display_exported = true;
	wlr_log(WLR_INFO, "Xwayland allocated DISPLAY=%s", server->xwayland->display_name);
	return true;
}

struct hit_result {
	struct toplevel *toplevel;
	struct wlr_surface *surface;
	double sx;
	double sy;
	uint32_t context;
	bool on_title_button;
	size_t title_button_index;
};

static struct toplevel *toplevel_from_scene_tree(struct wlr_scene_tree *tree) {
	while (tree != NULL && tree->node.data == NULL) tree = tree->node.parent;
	return tree ? tree->node.data : NULL;
}

static struct toplevel *toplevel_from_xdg(struct wlr_xdg_toplevel *xdg) {
	if (xdg == NULL || xdg->base->data == NULL) return NULL;
	struct toplevel *toplevel = toplevel_from_scene_tree(xdg->base->data);
	return toplevel != NULL && toplevel->xdg == xdg ? toplevel : NULL;
}

static struct wlr_surface *toplevel_surface(const struct toplevel *toplevel) {
	if (toplevel->xdg != NULL) return toplevel->xdg->base->surface;
	return toplevel->xwayland != NULL ? toplevel->xwayland->surface : NULL;
}

static void finish_surface_frame(struct wlr_surface *surface) {
	if (surface == NULL || !wlr_surface_has_buffer(surface)) return;
	struct timespec now;
	if (clock_gettime(CLOCK_MONOTONIC, &now) == 0)
		wlr_surface_send_frame_done(surface, &now);
}

static const char *xwayland_identity_value(const char *primary,
		const char *direct) {
	return primary != NULL && primary[0] != '\0' ? primary : direct;
}

static const char *toplevel_title(const struct toplevel *toplevel) {
	const char *title = toplevel->xdg != NULL ? toplevel->xdg->title : NULL;
	if (toplevel->xwayland != NULL)
		title = xwayland_identity_value(toplevel->xwayland->title,
			toplevel->xwayland_direct_name);
	return title != NULL ? title : "";
}

static struct toplevel *toplevel_for_surface(struct wlr_surface *surface) {
	if (surface == NULL) return NULL;
	surface = wlr_surface_get_root_surface(surface);
	struct wlr_xwayland_surface *xwayland =
		wlr_xwayland_surface_try_from_wlr_surface(surface);
	if (xwayland != NULL) return xwayland->data;
	struct wlr_xdg_popup *popup;
	while ((popup = wlr_xdg_popup_try_from_wlr_surface(surface)) != NULL) {
		if (popup->parent == NULL) return NULL;
		surface = wlr_surface_get_root_surface(popup->parent);
	}
	return toplevel_from_xdg(wlr_xdg_toplevel_try_from_wlr_surface(surface));
}

static bool surface_belongs_to_toplevel(struct wlr_surface *surface,
	struct toplevel *toplevel) {
	return toplevel_for_surface(surface) == toplevel;
}

static struct wtwm_client_identity toplevel_identity(
		const struct toplevel *toplevel) {
	if (toplevel == NULL) return (struct wtwm_client_identity){0};
	if (toplevel->xwayland != NULL)
		return (struct wtwm_client_identity){
			.name = xwayland_identity_value(toplevel->xwayland->title,
				toplevel->xwayland_direct_name),
			.resource_name = xwayland_identity_value(toplevel->xwayland->instance,
				toplevel->xwayland_direct_instance),
			.resource_class = xwayland_identity_value(toplevel->xwayland->class,
				toplevel->xwayland_direct_class),
		};
	return (struct wtwm_client_identity){
		.title = toplevel->xdg != NULL ? toplevel->xdg->title : NULL,
		.app_id = toplevel->xdg != NULL ? toplevel->xdg->app_id : NULL,
	};
}

static struct wtwm_session_identity session_identity(
		const struct toplevel *toplevel) {
	struct wtwm_client_identity identity = toplevel_identity(toplevel);
	if (toplevel->xwayland != NULL) {
		return (struct wtwm_session_identity){
			.kind = WTWM_SESSION_XWAYLAND,
			.name = (char *)identity.name,
			.resource_name = (char *)identity.resource_name,
			.resource_class = (char *)identity.resource_class,
		};
	}
	return (struct wtwm_session_identity){
		.kind = WTWM_SESSION_NATIVE,
		.title = (char *)identity.title,
		.app_id = (char *)identity.app_id,
	};
}

static enum wtwm_session_zoom_mode session_zoom_mode(
		enum wtwm_action_type mode) {
	switch (mode) {
	case WTWM_ACTION_ZOOM: return WTWM_SESSION_ZOOM_VERTICAL;
	case WTWM_ACTION_HORIZOOM: return WTWM_SESSION_ZOOM_HORIZONTAL;
	case WTWM_ACTION_FULLZOOM: return WTWM_SESSION_ZOOM_FULL;
	case WTWM_ACTION_LEFTZOOM: return WTWM_SESSION_ZOOM_LEFT;
	case WTWM_ACTION_RIGHTZOOM: return WTWM_SESSION_ZOOM_RIGHT;
	case WTWM_ACTION_TOPZOOM: return WTWM_SESSION_ZOOM_TOP;
	case WTWM_ACTION_BOTTOMZOOM: return WTWM_SESSION_ZOOM_BOTTOM;
	default: return WTWM_SESSION_ZOOM_NONE;
	}
}

static enum wtwm_action_type action_zoom_mode(
		enum wtwm_session_zoom_mode mode) {
	switch (mode) {
	case WTWM_SESSION_ZOOM_VERTICAL: return WTWM_ACTION_ZOOM;
	case WTWM_SESSION_ZOOM_HORIZONTAL: return WTWM_ACTION_HORIZOOM;
	case WTWM_SESSION_ZOOM_FULL: return WTWM_ACTION_FULLZOOM;
	case WTWM_SESSION_ZOOM_LEFT: return WTWM_ACTION_LEFTZOOM;
	case WTWM_SESSION_ZOOM_RIGHT: return WTWM_ACTION_RIGHTZOOM;
	case WTWM_SESSION_ZOOM_TOP: return WTWM_ACTION_TOPZOOM;
	case WTWM_SESSION_ZOOM_BOTTOM: return WTWM_ACTION_BOTTOMZOOM;
	default: return WTWM_ACTION_NOP;
	}
}

static bool xwayland_color(struct server *server, const char *name,
		struct wtwm_color *color) {
	if (server->xwayland == NULL || name == NULL || strlen(name) > UINT16_MAX)
		return false;
	xcb_connection_t *connection =
		xwayland_connection(server);
	if (connection == NULL) return false;
	xcb_screen_iterator_t screens = xcb_setup_roots_iterator(
		xcb_get_setup(connection));
	if (screens.rem == 0) return false;
	xcb_lookup_color_reply_t *reply = xcb_lookup_color_reply(connection,
		xcb_lookup_color(connection, screens.data->default_colormap,
			(uint16_t)strlen(name), name), NULL);
	if (reply == NULL) return false;
	*color = (struct wtwm_color){reply->exact_red, reply->exact_green,
		reply->exact_blue};
	free(reply);
	return true;
}

static struct wtwm_color color_result(struct server *server, const char *name) {
	struct wtwm_color parsed = {0, 0, 0};
	if (!wtwm_color_parse_literal(name, &parsed) &&
		!xwayland_color(server, name, &parsed)) {
		wlr_log(WLR_ERROR, "unable to resolve X11 color '%s'",
			name != NULL ? name : "");
	}
	if (server->color_mode == WTWM_COLOR_MODE_GRAYSCALE)
		parsed = wtwm_color_grayscale(parsed);
	else if (server->color_mode == WTWM_COLOR_MODE_MONOCHROME)
		parsed = wtwm_color_monochrome(parsed);
	return parsed;
}

static struct wtwm_color configured_color_result(struct server *server,
		const char *setting, const char *fallback,
		const struct toplevel *toplevel) {
	struct wtwm_client_identity identity = toplevel_identity(toplevel);
	const char *value = wtwm_config_color_value(&server->config, setting,
		server->color_mode, toplevel != NULL ? &identity : NULL);
	return color_result(server, value != NULL ? value : fallback);
}

static void configured_color(struct server *server, const char *setting,
		const char *fallback, const struct toplevel *toplevel,
		float color[static 4]) {
	struct wtwm_color parsed = configured_color_result(server, setting, fallback,
		toplevel);
	wtwm_color_to_float(&parsed, color);
}

static bool toplevel_matches(const struct wtwm_string_list *patterns,
		const struct toplevel *toplevel) {
	if (toplevel->xwayland != NULL) {
		struct wtwm_client_identity identity = toplevel_identity(toplevel);
		return wtwm_config_match_x11(patterns, identity.name,
			identity.resource_name, identity.resource_class);
	}
	return wtwm_config_match_native(patterns, toplevel->xdg->title,
		toplevel->xdg->app_id);
}

static bool should_decorate(const struct toplevel *toplevel) {
	if (toplevel->xwayland != NULL && toplevel->xwayland->override_redirect)
		return false;
	bool transient = toplevel->xwayland != NULL &&
		toplevel->xwayland->parent != NULL;
	return wtwm_window_has_title(toplevel->server->config.no_title,
		toplevel_matches(&toplevel->server->config.make_title_windows, toplevel),
		toplevel_matches(&toplevel->server->config.no_title_windows, toplevel),
		transient, toplevel->server->config.decorate_transients);
}

static bool window_list_rule(const struct wtwm_config *config,
		const char *directive, const struct wtwm_client_identity *identity,
		bool *bare) {
	bool matched = false;
	if (bare != NULL) *bare = false;
	for (size_t i = 0; i < config->window_list_count; ++i) {
		const struct wtwm_window_list *list = &config->window_lists[i];
		if (strcasecmp(list->directive, directive) != 0) continue;
		if (list->bare) {
			if (bare != NULL) *bare = true;
			matched = true;
		} else if (wtwm_config_match_client(&list->names, identity)) {
			matched = true;
		}
	}
	return matched;
}

static bool should_iconify_by_unmapping(const struct toplevel *toplevel) {
	struct wtwm_client_identity identity = toplevel_identity(toplevel);
	bool bare = false;
	bool named = false;
	for (size_t i = 0; i < toplevel->server->config.window_list_count; ++i) {
		const struct wtwm_window_list *list =
			&toplevel->server->config.window_lists[i];
		if (strcasecmp(list->directive, "IconifyByUnmapping") != 0) continue;
		if (list->bare) bare = true;
		else if (wtwm_config_match_client(&list->names, &identity)) named = true;
	}
	if (named) return true;
	if (!bare) return false;
	bool excluded = window_list_rule(&toplevel->server->config,
		"DontIconifyByUnmapping", &identity, NULL);
	return !excluded;
}

static bool initialize_toplevel_rules(struct toplevel *toplevel) {
	if (toplevel->rules_initialized || (toplevel->xwayland != NULL &&
			toplevel->xwayland->override_redirect)) return false;
	const struct wtwm_config *config = &toplevel->server->config;
	bool listed_auto_raise = toplevel_matches(&config->auto_raise_windows,
		toplevel);
	toplevel->auto_raise = listed_auto_raise || config->auto_raise;
	toplevel->iconify_by_unmapping = should_iconify_by_unmapping(toplevel);
	toplevel->rules_initialized = true;
	return true;
}

static bool should_start_iconified(const struct toplevel *toplevel,
		bool initial_rules) {
	return initial_rules && (toplevel->start_iconified_match ||
		toplevel_matches(&toplevel->server->config.start_iconified_windows,
			toplevel));
}

static void sync_toplevel_popups(struct toplevel *toplevel);

static int configured_border_width(const struct server *server) {
	return server->config.border_width;
}

static int configured_title_bar_height(const struct server *server) {
	return wtwm_title_bar_height(wtwm_measure_font_height(server->config.title_font),
		server->config.frame_padding);
}

static bool toplevel_has_frame(const struct toplevel *toplevel) {
	return toplevel->xwayland == NULL || !toplevel->xwayland->override_redirect;
}

static void toplevel_geometry(const struct toplevel *toplevel,
		struct wtwm_frame_geometry *geometry) {
	wtwm_frame_geometry(toplevel->width, toplevel->height,
		toplevel_has_frame(toplevel) ? toplevel->border_width : 0,
		toplevel->title_bar_height,
		toplevel_has_frame(toplevel) && toplevel->decorated, geometry);
}

static const char *toplevel_protocol_name(const struct toplevel *toplevel) {
	return toplevel->xwayland != NULL ? "xwayland" : "xdg_shell";
}

static unsigned sanitize_toplevel_client_size(struct toplevel *toplevel,
		const char *boundary, int requested_width, int requested_height,
		int *width, int *height) {
	unsigned adjustment = wtwm_client_size_sanitize(requested_width,
		requested_height, toplevel->width, toplevel->height, width, height);
	if (wtwm_client_size_adjusted(adjustment)) {
		wlr_log(WLR_DEBUG,
			"event=client_size protocol=%s boundary=%s outcome=adjusted "
			"requested_width=%d requested_height=%d width=%d height=%d "
			"adjustment=0x%x",
			toplevel_protocol_name(toplevel), boundary, requested_width,
			requested_height, *width, *height, adjustment);
	}
	return adjustment;
}

static bool normalize_xdg_surface_geometry(struct toplevel *toplevel,
		const char *boundary) {
#if WLR_VERSION_MAJOR > 0 || WLR_VERSION_MINOR >= 19
	struct wlr_box *geometry = &toplevel->xdg->base->geometry;
	if (wtwm_client_geometry_in_bounds(geometry->x, geometry->y,
			geometry->width, geometry->height)) return false;
	struct wlr_box requested = *geometry;
	struct wlr_box extents;
	wlr_surface_get_extents(toplevel->xdg->base->surface, &extents);
	int width, height;
	(void)wtwm_client_size_sanitize(extents.width, extents.height,
		toplevel->width, toplevel->height, &width, &height);
	int x = extents.x;
	int y = extents.y;
	if (x < -WTWM_CLIENT_SIZE_MAX) x = -WTWM_CLIENT_SIZE_MAX;
	else if (x > WTWM_CLIENT_SIZE_MAX) x = WTWM_CLIENT_SIZE_MAX;
	if (y < -WTWM_CLIENT_SIZE_MAX) y = -WTWM_CLIENT_SIZE_MAX;
	else if (y > WTWM_CLIENT_SIZE_MAX) y = WTWM_CLIENT_SIZE_MAX;
	*geometry = (struct wlr_box){x, y, width, height};
	wlr_log(WLR_DEBUG,
		"event=client_size protocol=xdg_shell boundary=%s outcome=adjusted "
		"requested_x=%d requested_y=%d requested_width=%d requested_height=%d "
		"x=%d y=%d width=%d height=%d adjustment=geometry_bounds",
		boundary, requested.x, requested.y, requested.width, requested.height,
		geometry->x, geometry->y, geometry->width, geometry->height);
	return true;
#else
	(void)toplevel;
	(void)boundary;
	return false;
#endif
}

#ifdef WTWM_TEST_CONTROL
static void test_trace_copy(char destination[TEST_TRACE_IDENTITY_MAX],
		const char *source) {
	if (source == NULL) source = "";
	(void)snprintf(destination, TEST_TRACE_IDENTITY_MAX, "%s", source);
}

static void test_trace_snapshot_identity(struct toplevel *toplevel) {
	struct wtwm_client_identity identity = toplevel_identity(toplevel);
	test_trace_copy(toplevel->test_title, toplevel_title(toplevel));
	const char *app_id = toplevel->xdg != NULL ? toplevel->xdg->app_id :
		identity.resource_class;
	test_trace_copy(toplevel->test_app_id, app_id);
	test_trace_copy(toplevel->test_instance, identity.resource_name);
	test_trace_copy(toplevel->test_class_name, identity.resource_class);
	test_trace_copy(toplevel->test_icon_name, toplevel->icon_name);
}

static int test_trace_stack_index(const struct toplevel *toplevel) {
	if (!toplevel->mapped || toplevel->placement_pending ||
			(toplevel->xwayland != NULL &&
			toplevel->xwayland->override_redirect)) return -1;
	int index = 0;
	struct toplevel *item;
	wl_list_for_each(item, &toplevel->server->toplevels, link) {
		if (item == toplevel) return index;
		++index;
	}
	return -1;
}

static struct test_trace_event *test_trace_append(struct toplevel *toplevel,
		const char *event, const char *context, int frame_x, int frame_y,
		int width, int height) {
	struct test_control *control = &toplevel->server->test_control;
	/* wlroots resets xdg-toplevel metadata before emitting its destroy signal.
	 * Retain the last pre-destroy snapshot so the final event keeps the stable
	 * protocol identity observed throughout the rest of the ledger. */
	if (strcmp(event, "destroy") != 0) test_trace_snapshot_identity(toplevel);
	uint64_t sequence = ++control->trace_next_sequence;
	if (control->trace_event_count == TEST_TRACE_MAX_EVENTS) {
		++control->trace_dropped;
		return NULL;
	}
	if (control->trace_event_count == control->trace_event_capacity) {
		size_t capacity = control->trace_event_capacity == 0 ?
			TEST_TRACE_INITIAL_CAPACITY : control->trace_event_capacity * 2;
		if (capacity > TEST_TRACE_MAX_EVENTS) capacity = TEST_TRACE_MAX_EVENTS;
		struct test_trace_event *events = realloc(control->trace_events,
			capacity * sizeof(*events));
		if (events == NULL) {
			++control->trace_dropped;
			return NULL;
		}
		control->trace_events = events;
		control->trace_event_capacity = capacity;
	}
	struct test_trace_event *trace =
		&control->trace_events[control->trace_event_count++];
	memset(trace, 0, sizeof(*trace));
	trace->sequence = sequence;
	trace->window_id = toplevel->test_id;
	(void)snprintf(trace->event, sizeof(trace->event), "%s", event);
	(void)snprintf(trace->context, sizeof(trace->context), "%s", context);
	(void)snprintf(trace->type, sizeof(trace->type), "%s",
		toplevel->xwayland != NULL ? "x11" : "wayland");
	test_trace_copy(trace->title, toplevel->test_title);
	test_trace_copy(trace->app_id, toplevel->test_app_id);
	test_trace_copy(trace->instance, toplevel->test_instance);
	test_trace_copy(trace->class_name, toplevel->test_class_name);
	test_trace_copy(trace->icon_name, toplevel->test_icon_name);
	struct wtwm_frame_geometry geometry;
	wtwm_frame_geometry(width, height,
		toplevel_has_frame(toplevel) ? toplevel->border_width : 0,
		toplevel->title_bar_height,
		toplevel_has_frame(toplevel) && toplevel->decorated, &geometry);
	trace->client_x = frame_x + geometry.content_x;
	trace->client_y = frame_y + geometry.content_y;
	trace->client_width = geometry.client_width;
	trace->client_height = geometry.client_height;
	trace->frame_x = frame_x;
	trace->frame_y = frame_y;
	trace->frame_width = geometry.frame_width;
	trace->frame_height = geometry.frame_height;
	trace->outer_width = geometry.outer_width;
	trace->outer_height = geometry.outer_height;
	trace->border_width = geometry.border_width;
	trace->title_bar_height = geometry.title_bar_height;
	trace->title_height = geometry.title_extent;
	trace->content_x = geometry.content_x;
	trace->content_y = geometry.content_y;
	trace->stack = test_trace_stack_index(toplevel);
	(void)snprintf(trace->placement, sizeof(trace->placement), "%s",
		wtwm_placement_kind_name(toplevel->placement_kind));
	trace->mapped = toplevel->mapped && !toplevel->placement_pending;
	trace->iconified = toplevel->iconified;
	trace->focused = surface_belongs_to_toplevel(
		toplevel->server->seat->keyboard_state.focused_surface, toplevel);
	trace->active = toplevel->server->focus == toplevel;
	return trace;
}

static void test_trace_toplevel_event_at(struct toplevel *toplevel,
		const char *event, const char *context, int frame_x, int frame_y,
		int width, int height) {
	(void)test_trace_append(toplevel, event, context,
		frame_x, frame_y, width, height);
}

static void test_trace_toplevel_event(struct toplevel *toplevel,
		const char *event, const char *context) {
	struct wtwm_frame_geometry geometry;
	toplevel_geometry(toplevel, &geometry);
	int frame_x = toplevel->frame_x;
	int frame_y = toplevel->frame_y;
	if (toplevel->tree != NULL) {
		frame_x = toplevel->tree->node.x;
		frame_y = toplevel->tree->node.y;
	} else if (toplevel->xwayland != NULL && !toplevel->frame_positioned) {
		frame_x = toplevel->xwayland->x - geometry.content_x;
		frame_y = toplevel->xwayland->y - geometry.content_y;
	}
	test_trace_toplevel_event_at(toplevel, event, context,
		frame_x, frame_y, toplevel->width, toplevel->height);
}

static void test_trace_assign_id(struct toplevel *toplevel) {
	toplevel->test_id = ++toplevel->server->test_control.trace_next_window_id;
}

static void test_trace_input_snapshot(struct server *server,
		const char *event) {
	struct toplevel *toplevel;
	wl_list_for_each(toplevel, &server->toplevels, link)
		test_trace_toplevel_event(toplevel, event, "input");
}
#else
static void test_trace_toplevel_event_at(struct toplevel *toplevel,
		const char *event, const char *context, int frame_x, int frame_y,
		int width, int height) {
	(void)toplevel;
	(void)event;
	(void)context;
	(void)frame_x;
	(void)frame_y;
	(void)width;
	(void)height;
}

static void test_trace_toplevel_event(struct toplevel *toplevel,
		const char *event, const char *context) {
	(void)toplevel;
	(void)event;
	(void)context;
}

static void test_trace_assign_id(struct toplevel *toplevel) {
	(void)toplevel;
}
#endif

static void xwayland_gravity_offsets(const struct toplevel *toplevel,
		int *gravity_x, int *gravity_y) {
	uint32_t gravity = XCB_GRAVITY_NORTH_WEST;
	if (toplevel->xwayland != NULL && toplevel->xwayland->size_hints != NULL &&
			(toplevel->xwayland->size_hints->flags &
				XCB_ICCCM_SIZE_HINT_P_WIN_GRAVITY) != 0)
		gravity = toplevel->xwayland->size_hints->win_gravity;
	switch (gravity) {
	case XCB_GRAVITY_NORTH_EAST:
	case XCB_GRAVITY_EAST:
	case XCB_GRAVITY_SOUTH_EAST: *gravity_x = 1; break;
	case XCB_GRAVITY_NORTH:
	case XCB_GRAVITY_CENTER:
	case XCB_GRAVITY_SOUTH: *gravity_x = 0; break;
	default: *gravity_x = -1; break;
	}
	switch (gravity) {
	case XCB_GRAVITY_SOUTH_WEST:
	case XCB_GRAVITY_SOUTH:
	case XCB_GRAVITY_SOUTH_EAST: *gravity_y = 1; break;
	case XCB_GRAVITY_WEST:
	case XCB_GRAVITY_CENTER:
	case XCB_GRAVITY_EAST: *gravity_y = 0; break;
	default: *gravity_y = -1; break;
	}
}

static struct wtwm_visual_config visual_config(const struct toplevel *toplevel) {
	struct wtwm_visual_config visual = wtwm_visual_config_defaults();
	visual.border_width = toplevel != NULL ? toplevel->border_width : 0;
	const struct wtwm_config *config = toplevel != NULL ?
		&toplevel->server->config : NULL;
	if (config != NULL) {
		visual.frame_padding = config->frame_padding;
		visual.title_padding = config->title_padding;
		visual.button_indent = config->button_indent;
		visual.title_button_border_width = config->title_button_border_width;
		visual.menu_border_width = config->menu_border_width;
		visual.menu_shadows = !config->no_menu_shadows;
	}
	return visual;
}

static bool load_visual_xbm(const struct server *server, const char *name,
		struct wtwm_xbm *bitmap) {
	if (name == NULL || name[0] == '\0' || name[0] == ':') return false;
	char expanded[4096];
	const char *candidate = name;
	if (name[0] == '~' && name[1] == '/') {
		const char *home = getenv("HOME");
		if (home != NULL && snprintf(expanded, sizeof(expanded), "%s/%s", home,
			name + 2) > 0) candidate = expanded;
	}
	char error[512];
	if (wtwm_xbm_load(bitmap, candidate, error, sizeof(error))) return true;
	if (name[0] != '/' && server->config.icon_directory[0] != '\0') {
		char directory[2048];
		const char *base = server->config.icon_directory;
		if (base[0] == '~' && base[1] == '/') {
			const char *home = getenv("HOME");
			if (home != NULL && snprintf(directory, sizeof(directory), "%s/%s",
				home, base + 2) > 0) base = directory;
		}
		if (snprintf(expanded, sizeof(expanded), "%s/%s", base, name) > 0 &&
			wtwm_xbm_load(bitmap, expanded, error, sizeof(error))) return true;
	}
	wlr_log(WLR_ERROR, "unable to load XBM '%s': %s", name, error);
	return false;
}

static bool cursor_role_matches(const char *configured, const char *role) {
	if (strcasecmp(configured, role) == 0) return true;
	return (strcasecmp(role, "Frame") == 0 && strcasecmp(configured, "F") == 0) ||
		(strcasecmp(role, "Title") == 0 && strcasecmp(configured, "T") == 0) ||
		(strcasecmp(role, "Icon") == 0 && strcasecmp(configured, "I") == 0);
}

static const char *default_cursor_name(const char *role) {
	if (strcasecmp(role, "Move") == 0 || strcasecmp(role, "Resize") == 0)
		return "fleur";
	if (strcasecmp(role, "Menu") == 0) return "sb_left_arrow";
	if (strcasecmp(role, "Button") == 0) return "hand2";
	if (strcasecmp(role, "Wait") == 0) return "watch";
	if (strcasecmp(role, "Select") == 0) return "dot";
	if (strcasecmp(role, "Destroy") == 0) return "pirate";
	return "top_left_arrow";
}

static const struct wtwm_cursor *configured_cursor(const struct server *server,
		const char *role) {
	for (size_t i = server->config.cursor_count; i > 0; --i)
		if (cursor_role_matches(server->config.cursors[i - 1].role, role))
			return &server->config.cursors[i - 1];
	return NULL;
}

static void set_cursor_role(struct server *server, const char *role) {
	if (strcmp(server->cursor_role, role) == 0) return;
	const struct wtwm_cursor *cursor = configured_cursor(server, role);
	if (cursor != NULL && cursor->mask[0] != '\0') {
		struct wtwm_xbm source;
		struct wtwm_xbm mask;
		wtwm_xbm_init(&source);
		wtwm_xbm_init(&mask);
		if (load_visual_xbm(server, cursor->source, &source) &&
				load_visual_xbm(server, cursor->mask, &mask)) {
			float foreground[4], background[4];
			configured_color(server, "PointerForeground", "black", NULL,
				foreground);
			configured_color(server, "PointerBackground", "white", NULL,
				background);
			struct wlr_buffer *buffer = wtwm_render_xbm_cursor(&source, &mask,
				foreground, background);
			if (buffer != NULL) {
				int hotspot_x = source.x_hot >= 0 ? source.x_hot : 0;
				int hotspot_y = source.y_hot >= 0 ? source.y_hot : 0;
				wlr_cursor_set_buffer(server->cursor, buffer, hotspot_x, hotspot_y,
					1.0f);
				if (server->configured_cursor_buffer != NULL)
					wlr_buffer_drop(server->configured_cursor_buffer);
				server->configured_cursor_buffer = buffer;
				(void)snprintf(server->cursor_role, sizeof(server->cursor_role),
					"%s", role);
				wtwm_xbm_finish(&mask);
				wtwm_xbm_finish(&source);
				return;
			}
		}
		wtwm_xbm_finish(&mask);
		wtwm_xbm_finish(&source);
	}
	const char *name = cursor != NULL && cursor->mask[0] == '\0' ?
		cursor->source : default_cursor_name(role);
	wlr_cursor_set_xcursor(server->cursor, server->cursor_manager, name);
	if (server->configured_cursor_buffer != NULL) {
		wlr_buffer_drop(server->configured_cursor_buffer);
		server->configured_cursor_buffer = NULL;
	}
	(void)snprintf(server->cursor_role, sizeof(server->cursor_role), "%s", role);
}

static bool create_title_buttons(struct toplevel *toplevel) {
	struct server *server = toplevel->server;
	size_t defaults = server->config.no_defaults ? 0 : 2;
	toplevel->title_button_count = server->config.title_button_count + defaults;
	if (toplevel->title_button_count == 0) return true;
	toplevel->title_buttons = calloc(toplevel->title_button_count,
		sizeof(*toplevel->title_buttons));
	if (toplevel->title_buttons == NULL) return false;
	float border[4], background[4];
	configured_color(server, "TitleForeground", "black", toplevel, border);
	configured_color(server, "TitleBackground", "white", toplevel, background);
	size_t output = 0;
	if (!server->config.no_defaults) {
		toplevel->title_buttons[output].right_side = false;
		(void)snprintf(toplevel->title_buttons[output].bitmap, WTWM_NAME_MAX,
			":iconify");
		toplevel->title_buttons[output].action.type = WTWM_ACTION_ICONIFY;
		++output;
	}
	for (size_t side = 0; side < 2; ++side)
		for (size_t i = 0; i < server->config.title_button_count; ++i) {
			const struct wtwm_title_button *configured =
				&server->config.title_buttons[i];
			if (configured->right_side != (side != 0)) continue;
			struct title_button_view *button = &toplevel->title_buttons[output++];
			button->right_side = configured->right_side;
			button->action = configured->action;
			(void)snprintf(button->bitmap, sizeof(button->bitmap), "%s",
				configured->bitmap);
		}
	if (!server->config.no_defaults) {
		struct title_button_view *button = &toplevel->title_buttons[output++];
		button->right_side = true;
		(void)snprintf(button->bitmap, sizeof(button->bitmap), ":resize");
		button->action.type = WTWM_ACTION_RESIZE;
	}
	for (size_t i = 0; i < output; ++i) {
		struct title_button_view *button = &toplevel->title_buttons[i];
		button->border = wlr_scene_rect_create(toplevel->title_tree, 1, 1, border);
		button->background = wlr_scene_rect_create(toplevel->title_tree, 1, 1,
			background);
		button->bitmap_node = wlr_scene_buffer_create(toplevel->title_tree, NULL);
		if (button->border == NULL || button->background == NULL ||
				button->bitmap_node == NULL) return false;
	}
	return output == toplevel->title_button_count;
}

static bool create_title_scene(struct toplevel *toplevel) {
	float title[4];
	configured_color(toplevel->server, "TitleBackground", "white", toplevel,
		title);
	toplevel->title_tree = wlr_scene_tree_create(toplevel->tree);
	if (toplevel->title_tree == NULL) return false;
	toplevel->title = wlr_scene_rect_create(toplevel->title_tree, 1, 1, title);
	toplevel->focus_mark = wlr_scene_buffer_create(toplevel->title_tree, NULL);
	toplevel->title_text = wlr_scene_buffer_create(toplevel->title_tree, NULL);
	return toplevel->title != NULL && toplevel->focus_mark != NULL &&
		toplevel->title_text != NULL && create_title_buttons(toplevel);
}

static const char *title_highlight_bitmap(const struct server *server) {
	for (size_t i = server->config.pixmap_count; i > 0; --i)
		if (strcasecmp(server->config.pixmaps[i - 1].name,
				"TitleHighlight") == 0)
			return server->config.pixmaps[i - 1].value;
	return NULL;
}

static void update_title_text(struct toplevel *toplevel) {
	if (toplevel->title_text == NULL) return;
	int font_height = 1;
	int font_ascent = 1;
	(void)wtwm_measure_font_metrics(toplevel->server->config.title_font,
		&font_height, &font_ascent);
	toplevel->title_bar_height = wtwm_title_bar_height(font_height,
		toplevel->server->config.frame_padding);
	float foreground[4];
	configured_color(toplevel->server, "TitleForeground", "black", toplevel,
		foreground);
	int width = 0, height = 0;
	struct wlr_buffer *buffer = wtwm_render_text(toplevel_title(toplevel),
		toplevel->server->config.title_font, foreground, &width, &height);
	if (buffer == NULL) return;
	toplevel->title_text_width = width;
	toplevel->title_text_height = height;
	toplevel->title_font_ascent = font_ascent;
	wlr_scene_buffer_set_buffer(toplevel->title_text, buffer);
	wlr_buffer_drop(buffer);
}

static void update_decoration(struct toplevel *toplevel) {
	struct wtwm_frame_geometry geometry;
	toplevel_geometry(toplevel, &geometry);
	toplevel->title_height = geometry.title_extent;
	int border = geometry.border_width;
	float border_color[4], title_color[4], foreground[4];
	configured_color(toplevel->server, "BorderColor", "black", toplevel,
		border_color);
	configured_color(toplevel->server, "TitleBackground", "white", toplevel,
		title_color);
	configured_color(toplevel->server, "TitleForeground", "black", toplevel,
		foreground);
	wlr_scene_rect_set_color(toplevel->frame, border_color);
	float tile_foreground[4], tile_background[4];
	configured_color(toplevel->server, "BorderTileForeground", "black", toplevel,
		tile_foreground);
	configured_color(toplevel->server, "BorderTileBackground", "white", toplevel,
		tile_background);
	wlr_scene_rect_set_color(toplevel->title, title_color);
	unsigned int left_count = 0;
	unsigned int right_count = 0;
	for (size_t i = 0; i < toplevel->title_button_count; ++i) {
		if (toplevel->title_buttons[i].right_side) ++right_count;
		else ++left_count;
	}
	struct wtwm_client_identity identity = toplevel_identity(toplevel);
	bool has_title_highlight = !wtwm_config_window_list_matches(
		&toplevel->server->config, "NoTitleHighlight", &identity);
	struct wtwm_visual_config visual = visual_config(toplevel);
	int font_height = toplevel->title_text_height > 0 ?
		toplevel->title_text_height : wtwm_measure_font_height(
			toplevel->server->config.title_font);
	int font_ascent = toplevel->title_font_ascent > 0 ?
		toplevel->title_font_ascent : font_height;
	struct wtwm_title_layout layout;
	wtwm_title_layout_compute(&visual, geometry.client_width, font_height,
		font_ascent, toplevel->title_text_width, left_count, right_count,
		has_title_highlight, &layout);
	int title_width = geometry.client_width;
	int title_x = border;
	struct wtwm_squeeze_rule squeeze;
	if (wtwm_config_squeeze_rule(&toplevel->server->config, &identity,
			&squeeze)) {
		title_width = layout.squeezed_title_width;
		enum wtwm_title_justification justification =
			squeeze.justification == WTWM_SQUEEZE_CENTER ?
				WTWM_TITLE_JUSTIFY_CENTER :
			(squeeze.justification == WTWM_SQUEEZE_RIGHT ?
				WTWM_TITLE_JUSTIFY_RIGHT : WTWM_TITLE_JUSTIFY_LEFT);
		int reference_x = wtwm_title_squeeze_x(geometry.client_width,
			title_width, border, justification, squeeze.numerator,
			squeeze.denominator);
		title_x = 2 * border + reference_x;
		wtwm_title_layout_compute(&visual, title_width, font_height,
			font_ascent, toplevel->title_text_width, left_count, right_count,
			has_title_highlight, &layout);
	}
	wlr_scene_rect_set_size(toplevel->frame,
		geometry.outer_width, geometry.outer_height);
	static const unsigned char border_bits[] = {0x02, 0x01};
	struct wlr_buffer *frame_pattern = wtwm_render_pattern(
		geometry.outer_width, geometry.outer_height, border_bits, 2, 2,
		tile_foreground, tile_background);
	if (frame_pattern != NULL) {
		wlr_scene_buffer_set_buffer(toplevel->frame_pattern, frame_pattern);
		wlr_buffer_drop(frame_pattern);
	}
	bool border_highlight = !wtwm_config_window_list_matches(
		&toplevel->server->config, "NoHighlight", &identity);
	wlr_scene_node_set_enabled(&toplevel->frame_pattern->node,
		border_highlight && toplevel->server->focus != toplevel &&
		toplevel_has_frame(toplevel));
	wlr_scene_rect_set_size(toplevel->title,
		layout.title.width, layout.title.height > 0 ? layout.title.height : 1);
	wlr_scene_node_set_position(&toplevel->title_tree->node, title_x, border);
	static const unsigned char gray_bits[] = {0x02, 0x01};
	const unsigned char *highlight_bits = gray_bits;
	unsigned int highlight_width = 2;
	unsigned int highlight_height = 2;
	struct wtwm_xbm highlight_bitmap;
	wtwm_xbm_init(&highlight_bitmap);
	const char *highlight_name = title_highlight_bitmap(toplevel->server);
	if (highlight_name != NULL && load_visual_xbm(toplevel->server,
			highlight_name, &highlight_bitmap)) {
		highlight_bits = highlight_bitmap.data;
		highlight_width = highlight_bitmap.width;
		highlight_height = highlight_bitmap.height;
	}
	struct wlr_buffer *highlight = wtwm_render_pattern(
		layout.focus_highlight.width, layout.focus_highlight.height,
		highlight_bits, highlight_width, highlight_height, foreground, title_color);
	if (highlight != NULL) {
		wlr_scene_buffer_set_buffer(toplevel->focus_mark, highlight);
		wlr_buffer_drop(highlight);
	}
	wtwm_xbm_finish(&highlight_bitmap);
	wlr_scene_node_set_position(&toplevel->focus_mark->node,
		layout.focus_highlight.x, layout.focus_highlight.y);
	wlr_scene_node_set_enabled(&toplevel->focus_mark->node,
		toplevel->server->focus == toplevel && toplevel->decorated &&
		layout.focus_highlight_visible);
	unsigned int left_index = 0;
	unsigned int right_index = 0;
	for (size_t i = 0; i < toplevel->title_button_count; ++i) {
		struct title_button_view *button = &toplevel->title_buttons[i];
		struct wtwm_visual_box box;
		unsigned int index = button->right_side ? right_index++ : left_index++;
		bool valid = wtwm_title_button_box(&layout, button->right_side, index,
			&box);
		wlr_scene_node_set_enabled(&button->border->node,
			valid && toplevel->decorated);
		wlr_scene_node_set_enabled(&button->background->node,
			valid && toplevel->decorated);
		wlr_scene_node_set_enabled(&button->bitmap_node->node,
			valid && toplevel->decorated);
		if (!valid) continue;
		wlr_scene_rect_set_color(button->border, foreground);
		wlr_scene_rect_set_color(button->background, title_color);
		wlr_scene_rect_set_size(button->border, box.width, box.height);
		wlr_scene_rect_set_size(button->background, layout.button_inner_size,
			layout.button_inner_size);
		wlr_scene_node_set_position(&button->border->node, box.x, box.y);
		wlr_scene_node_set_position(&button->background->node,
			box.x + layout.button_border_width,
			box.y + layout.button_border_width);
		wlr_scene_node_set_position(&button->bitmap_node->node,
			box.x + layout.button_border_width,
			box.y + layout.button_border_width);
		struct wlr_buffer *button_bitmap = NULL;
		if (button->bitmap[0] == ':')
			button_bitmap = wtwm_render_builtin_title(button->bitmap,
				layout.button_inner_size, foreground);
		else {
			struct wtwm_xbm bitmap;
			wtwm_xbm_init(&bitmap);
			if (load_visual_xbm(toplevel->server, button->bitmap, &bitmap))
				button_bitmap = wtwm_render_xbm_title(&bitmap,
					layout.button_inner_size, foreground);
			wtwm_xbm_finish(&bitmap);
			if (button_bitmap == NULL)
				button_bitmap = wtwm_render_builtin_title(":question",
					layout.button_inner_size, foreground);
		}
		if (button_bitmap != NULL) {
			wlr_scene_buffer_set_buffer(button->bitmap_node, button_bitmap);
			wlr_buffer_drop(button_bitmap);
		}
	}
	int clipped_text_width = layout.title.width - layout.text.x;
	if (clipped_text_width > toplevel->title_text_width)
		clipped_text_width = toplevel->title_text_width;
	if (clipped_text_width < 0) clipped_text_width = 0;
	if (clipped_text_width > 0) {
		struct wlr_fbox text_source = {
			.width = clipped_text_width,
			.height = toplevel->title_text_height,
		};
		wlr_scene_buffer_set_source_box(toplevel->title_text, &text_source);
		wlr_scene_buffer_set_dest_size(toplevel->title_text, clipped_text_width,
			toplevel->title_text_height);
	}
	wlr_scene_node_set_enabled(&toplevel->title_text->node,
		toplevel->decorated && clipped_text_width > 0);
	wlr_scene_node_set_position(&toplevel->title_text->node,
		layout.text.x, layout.text.y);
	if (toplevel->content != NULL)
		wlr_scene_node_set_position(&toplevel->content->node,
			geometry.content_x, geometry.content_y);
	sync_toplevel_popups(toplevel);
}

static void set_decorated(struct toplevel *toplevel, bool enabled) {
	toplevel->decorated = enabled;
	if (toplevel->title == NULL) return;
	wlr_scene_node_set_enabled(&toplevel->frame->node, toplevel_has_frame(toplevel));
	wlr_scene_node_set_enabled(&toplevel->title_tree->node, enabled);
	wlr_scene_node_set_enabled(&toplevel->focus_mark->node, false);
	update_decoration(toplevel);
}

static struct toplevel *icon_manager_toplevel(struct server *server,
		uint64_t identity) {
	struct toplevel *toplevel;
	wl_list_for_each(toplevel, &server->toplevels, link)
		if (toplevel->icon_identity == identity) return toplevel;
	return NULL;
}

static const char *icon_manager_label(const struct toplevel *toplevel) {
	return toplevel->icon_name != NULL && toplevel->icon_name[0] != '\0' ?
		toplevel->icon_name : toplevel_title(toplevel);
}

static bool icon_manager_transient(const struct toplevel *toplevel) {
	return toplevel->xwayland != NULL ? toplevel->xwayland->parent != NULL :
		(toplevel->xdg != NULL && toplevel->xdg->parent != NULL);
}

static bool icon_manager_shows_toplevel(const struct toplevel *toplevel) {
	struct server *server = toplevel->server;
	if (server->config.no_icon_managers || icon_manager_transient(toplevel) ||
			(toplevel->xwayland != NULL &&
			toplevel->xwayland->override_redirect)) return false;
	struct wtwm_client_identity identity = toplevel_identity(toplevel);
	bool hidden = window_list_rule(&server->config,
		"IconManagerDontShow", &identity, NULL);
	bool shown = window_list_rule(&server->config,
		"IconManagerShow", &identity, NULL);
	return !hidden || shown;
}

static uint64_t icon_manager_for_toplevel(const struct toplevel *toplevel) {
	struct wtwm_client_identity identity = toplevel_identity(toplevel);
	for (unsigned pass = 0; pass < 3; ++pass)
		for (size_t i = 0; i < toplevel->server->config.icon_manager_count; ++i)
			if (icon_selector_matches(&identity,
					toplevel->server->config.icon_managers[i].window_name, pass)) {
				uint64_t candidate = (uint64_t)i + 2;
				if (wtwm_icon_manager_find(&toplevel->server->icon_managers,
						candidate) != NULL) return candidate;
			}
	return 1;
}

static const char *icon_manager_geometry(const struct server *server,
		uint64_t identity) {
	if (identity == 1) return server->config.icon_manager_geometry;
	size_t index = (size_t)(identity - 2);
	return index < server->config.icon_manager_count ?
		server->config.icon_managers[index].geometry : "";
}

static bool parse_manager_number(const char **cursor, long *value) {
	if (!isdigit((unsigned char)**cursor)) return false;
	errno = 0;
	char *end = NULL;
	long result = strtol(*cursor, &end, 10);
	if (errno != 0 || end == *cursor) return false;
	*cursor = end;
	*value = result;
	return true;
}

static void icon_manager_box(const struct server *server, uint64_t identity,
		int packed_width, int packed_height, int *x, int *y, int *width) {
	const char *cursor = icon_manager_geometry(server, identity);
	int requested_width = 150;
	long geometry_width = 0;
	long ignored_height = 0;
	long offset_x = 0;
	long offset_y = 0;
	bool negative_x = false;
	bool negative_y = false;
	if (cursor != NULL && *cursor == '=') ++cursor;
	if (cursor != NULL && parse_manager_number(&cursor, &geometry_width) &&
			(*cursor == 'x' || *cursor == 'X')) {
		++cursor;
		if (!parse_manager_number(&cursor, &ignored_height)) cursor = "";
		else if (geometry_width > 0 && geometry_width <= INT_MAX)
			requested_width = (int)geometry_width;
	}
	if (cursor != NULL && (*cursor == '+' || *cursor == '-')) {
		negative_x = *cursor++ == '-';
		if (!parse_manager_number(&cursor, &offset_x)) offset_x = 0;
		if (*cursor == '+' || *cursor == '-') {
			negative_y = *cursor++ == '-';
			if (!parse_manager_number(&cursor, &offset_y)) offset_y = 0;
		}
	}
	struct wlr_box layout = {0};
	wlr_output_layout_get_box(server->output_layout, NULL, &layout);
	if (layout.width <= 0) layout.width = 800;
	if (layout.height <= 0) layout.height = 600;
	*width = packed_width > 0 ? packed_width : requested_width;
	*x = negative_x ? layout.x + layout.width - *width - (int)offset_x :
		layout.x + (int)offset_x;
	*y = negative_y ? layout.y + layout.height - packed_height - (int)offset_y :
		layout.y + (int)offset_y;
}

static void clear_icon_manager_text_cache(struct toplevel *toplevel) {
	if (toplevel->icon_manager_text_buffer != NULL)
		wlr_buffer_drop(toplevel->icon_manager_text_buffer);
	toplevel->icon_manager_text_buffer = NULL;
	free(toplevel->icon_manager_text_label);
	toplevel->icon_manager_text_label = NULL;
	free(toplevel->icon_manager_text_font);
	toplevel->icon_manager_text_font = NULL;
	toplevel->icon_manager_text_width = 0;
	toplevel->icon_manager_text_height = 0;
}

static void clear_icon_manager_render_cache(struct toplevel *toplevel) {
	clear_icon_manager_text_cache(toplevel);
	if (toplevel->icon_manager_marker_buffer != NULL)
		wlr_buffer_drop(toplevel->icon_manager_marker_buffer);
	toplevel->icon_manager_marker_buffer = NULL;
	toplevel->icon_manager_marker_size = 0;
}

static struct wlr_buffer *cached_icon_manager_text(struct toplevel *toplevel,
		const char *label, const float color[4], int *width, int *height) {
	const char *font = toplevel->server->config.icon_manager_font;
	if (toplevel->icon_manager_text_buffer == NULL ||
			toplevel->icon_manager_text_label == NULL ||
			toplevel->icon_manager_text_font == NULL ||
			strcmp(toplevel->icon_manager_text_label, label) != 0 ||
			strcmp(toplevel->icon_manager_text_font, font) != 0 ||
			memcmp(toplevel->icon_manager_text_color, color,
				sizeof(toplevel->icon_manager_text_color)) != 0) {
		clear_icon_manager_text_cache(toplevel);
		toplevel->icon_manager_text_buffer = wtwm_render_text(label, font, color,
			&toplevel->icon_manager_text_width,
			&toplevel->icon_manager_text_height);
		if (toplevel->icon_manager_text_buffer != NULL) {
			toplevel->icon_manager_text_label = strdup(label);
			toplevel->icon_manager_text_font = strdup(font);
			memcpy(toplevel->icon_manager_text_color, color,
				sizeof(toplevel->icon_manager_text_color));
		}
	}
	*width = toplevel->icon_manager_text_width;
	*height = toplevel->icon_manager_text_height;
	return toplevel->icon_manager_text_buffer;
}

static struct wlr_buffer *cached_icon_manager_marker(struct toplevel *toplevel,
		const float color[4]) {
	if (toplevel->icon_manager_marker_buffer == NULL ||
			toplevel->icon_manager_marker_size != 11 ||
			memcmp(toplevel->icon_manager_marker_color, color,
				sizeof(toplevel->icon_manager_marker_color)) != 0) {
		if (toplevel->icon_manager_marker_buffer != NULL)
			wlr_buffer_drop(toplevel->icon_manager_marker_buffer);
		toplevel->icon_manager_marker_buffer =
			wtwm_render_icon_manager_marker(color);
		toplevel->icon_manager_marker_size = 11;
		memcpy(toplevel->icon_manager_marker_color, color,
			sizeof(toplevel->icon_manager_marker_color));
	}
	return toplevel->icon_manager_marker_buffer;
}

static void create_icon_manager_outline(struct wlr_scene_tree *parent,
		int inset, int width, int height, const float color[4]) {
	int outline_width = width - 2 * inset;
	int outline_height = height - 2 * inset;
	if (outline_width < 1 || outline_height < 1) return;
	struct wlr_scene_rect *top = wlr_scene_rect_create(parent,
		outline_width, 1, color);
	struct wlr_scene_rect *bottom = wlr_scene_rect_create(parent,
		outline_width, 1, color);
	struct wlr_scene_rect *left = wlr_scene_rect_create(parent,
		1, outline_height, color);
	struct wlr_scene_rect *right = wlr_scene_rect_create(parent,
		1, outline_height, color);
	if (top != NULL) wlr_scene_node_set_position(&top->node, inset, inset);
	if (bottom != NULL)
		wlr_scene_node_set_position(&bottom->node, inset,
			inset + outline_height - 1);
	if (left != NULL) wlr_scene_node_set_position(&left->node, inset, inset);
	if (right != NULL)
		wlr_scene_node_set_position(&right->node,
			inset + outline_width - 1, inset);
}

static void refresh_icon_managers(struct server *server) {
	for (size_t i = 0; i < server->icon_manager_view_count; ++i) {
		if (server->icon_manager_views[i].tree != NULL)
			wlr_scene_node_destroy(&server->icon_manager_views[i].tree->node);
	}
	memset(server->icon_manager_views, 0, sizeof(server->icon_manager_views));
	server->icon_manager_view_count = server->icon_managers.manager_count;
	if (server->icon_manager_tree == NULL) return;
	int font_height = wtwm_measure_font_height(server->config.icon_manager_font);
	int row_height = font_height + 10;
	if (row_height < 12) row_height = 12;
	for (size_t index = 0; index < server->icon_managers.manager_count; ++index) {
		const struct wtwm_icon_manager_model *manager =
			&server->icon_managers.managers[index];
		struct icon_manager_view *view = &server->icon_manager_views[index];
		view->identity = manager->identity;
		view->row_height = row_height;
		int requested_width = 150;
		int ignored_x = 0;
		int ignored_y = 0;
		icon_manager_box(server, manager->identity, 0, row_height,
			&ignored_x, &ignored_y, &requested_width);
		size_t columns = manager->current_columns > 0 ?
			manager->current_columns : 1;
		int packed_width = requested_width;
		if (manager->entry_count > 0 && columns < manager->columns)
			packed_width = requested_width * (int)columns / (int)manager->columns;
		if (packed_width < (int)columns) packed_width = (int)columns;
		view->height = (int)(manager->current_rows > 0 ? manager->current_rows : 1) *
			row_height;
		icon_manager_box(server, manager->identity, packed_width, view->height,
			&view->x, &view->y, &view->width);
		view->tree = wlr_scene_tree_create(server->icon_manager_tree);
		if (view->tree == NULL) continue;
		float foreground[4], background[4];
		configured_color(server, "IconManagerForeground", "black", NULL,
			foreground);
		configured_color(server, "IconManagerBackground", "white", NULL,
			background);
		float border[4];
		configured_color(server, "BorderColor", "black", NULL, border);
		wlr_scene_rect_create(view->tree, view->width + 2, view->height + 2,
			border);
		struct wlr_scene_rect *inside = wlr_scene_rect_create(view->tree,
			view->width, view->height, background);
		if (inside != NULL) wlr_scene_node_set_position(&inside->node, 1, 1);
		int cell_width = view->width / (int)columns;
		if (cell_width < 1) cell_width = 1;
		for (size_t position = 0; position < manager->entry_count; ++position) {
			const struct wtwm_icon_manager_entry *entry = wtwm_icon_manager_entry_at(
				&server->icon_managers, manager->identity, position);
			struct toplevel *toplevel = entry != NULL ?
				icon_manager_toplevel(server, entry->identity) : NULL;
			if (entry == NULL || toplevel == NULL) continue;
			struct wlr_scene_tree *row = wlr_scene_tree_create(view->tree);
			if (row == NULL) continue;
			row->node.data = toplevel;
			wlr_scene_node_set_position(&row->node,
				1 + (int)entry->column * cell_width,
				1 + (int)entry->row * row_height);
			float row_background[4], row_border[4], row_foreground[4];
			configured_color(server, "IconManagerBackground", "white", toplevel,
				row_background);
			configured_color(server, "IconManagerForeground", "black", toplevel,
				row_foreground);
			bool active = server->icon_managers.active_entry_identity ==
				entry->identity;
			if (active)
				configured_color(server, "IconManagerHighlight", "black", toplevel,
					row_border);
			else memcpy(row_border, row_foreground, sizeof(row_border));
			wlr_scene_rect_create(row, cell_width, row_height, row_background);
			create_icon_manager_outline(row, 2, cell_width, row_height,
				row_foreground);
			if (active) {
				create_icon_manager_outline(row, 0, cell_width, row_height,
					row_border);
				create_icon_manager_outline(row, 1, cell_width, row_height,
					row_border);
			}
			if (toplevel->iconified) {
				struct wlr_buffer *marker = cached_icon_manager_marker(toplevel,
					row_foreground);
				if (marker != NULL) {
					struct wlr_scene_buffer *button = wlr_scene_buffer_create(row,
						marker);
					if (button != NULL)
						wlr_scene_node_set_position(&button->node, 5,
							(row_height - 11) / 2);
				}
			}
			int text_width = 0;
			int text_height = 0;
			struct wlr_buffer *text = cached_icon_manager_text(toplevel,
				entry->label, row_foreground,
				&text_width, &text_height);
			if (text != NULL) {
				struct wlr_scene_buffer *node = wlr_scene_buffer_create(row, text);
				if (node != NULL) {
					int text_x = 22;
					int available = cell_width - text_x - 2;
					if (available > 0 && available < text_width) {
						struct wlr_fbox source = {.width = available,
							.height = text_height};
						wlr_scene_buffer_set_source_box(node, &source);
						wlr_scene_buffer_set_dest_size(node, available, text_height);
					}
					wlr_scene_node_set_position(&node->node, text_x, 4);
				}
			}
		}
		wlr_scene_node_set_position(&view->tree->node, view->x, view->y);
		wlr_scene_node_set_enabled(&view->tree->node,
			manager->visible && manager->entry_count > 0);
		if (manager->visible) wlr_scene_node_raise_to_top(&view->tree->node);
	}
}

static void initialize_icon_managers(struct server *server) {
	wtwm_icon_manager_state_init(&server->icon_managers);
	if (server->config.no_icon_managers) return;
	size_t columns = server->config.icon_manager_columns > 0 ?
		(size_t)server->config.icon_manager_columns : 1;
	if (columns > WTWM_ICON_MANAGER_MAX_ENTRIES)
		columns = WTWM_ICON_MANAGER_MAX_ENTRIES;
	(void)wtwm_icon_manager_add(&server->icon_managers, 1, "TWM Icons",
		columns, server->config.sort_icon_manager,
		server->config.show_icon_manager);
	(void)wtwm_icon_manager_set_case_sensitive(&server->icon_managers, 1,
		server->config.case_sensitive);
	for (size_t i = 0; i < server->config.icon_manager_count &&
			server->icon_managers.manager_count < WTWM_ICON_MANAGER_MAX_MANAGERS;
			++i) {
		columns = server->config.icon_managers[i].columns > 0 ?
			(size_t)server->config.icon_managers[i].columns : 1;
		if (columns > WTWM_ICON_MANAGER_MAX_ENTRIES)
			columns = WTWM_ICON_MANAGER_MAX_ENTRIES;
		uint64_t identity = (uint64_t)i + 2;
		(void)wtwm_icon_manager_add(&server->icon_managers, identity,
			server->config.icon_managers[i].window_name, columns,
			server->config.sort_icon_manager, true);
		(void)wtwm_icon_manager_set_case_sensitive(&server->icon_managers,
			identity, server->config.case_sensitive);
	}
	refresh_icon_managers(server);
}

static void remove_icon_manager_toplevel(struct toplevel *toplevel) {
	if (toplevel->icon_manager_identity == 0) return;
	(void)wtwm_icon_manager_entry_remove(&toplevel->server->icon_managers,
		toplevel->icon_identity);
	toplevel->icon_manager_identity = 0;
	refresh_icon_managers(toplevel->server);
}

static void sync_icon_manager_toplevel(struct toplevel *toplevel) {
	if (!toplevel->mapped || !icon_manager_shows_toplevel(toplevel)) {
		remove_icon_manager_toplevel(toplevel);
		return;
	}
	uint64_t manager_identity = icon_manager_for_toplevel(toplevel);
	const char *label = icon_manager_label(toplevel);
	const struct wtwm_icon_manager_entry *entry = wtwm_icon_manager_entry_find(
		&toplevel->server->icon_managers, toplevel->icon_identity);
	if (entry == NULL) {
		if (wtwm_icon_manager_entry_add(&toplevel->server->icon_managers,
				manager_identity, toplevel->icon_identity, label) !=
				WTWM_ICON_MANAGER_APPLIED) return;
	} else {
		(void)wtwm_icon_manager_entry_update(&toplevel->server->icon_managers,
			toplevel->icon_identity, manager_identity, label);
	}
	toplevel->icon_manager_identity = manager_identity;
	refresh_icon_managers(toplevel->server);
}

static void reserve_icon_manager_toplevel(struct toplevel *toplevel) {
	if (toplevel->icon_manager_identity != 0 ||
			!icon_manager_shows_toplevel(toplevel)) return;
	uint64_t manager_identity = icon_manager_for_toplevel(toplevel);
	if (wtwm_icon_manager_entry_add(&toplevel->server->icon_managers,
			manager_identity, toplevel->icon_identity,
			icon_manager_label(toplevel)) != WTWM_ICON_MANAGER_APPLIED) return;
	toplevel->icon_manager_identity = manager_identity;
}

static bool icon_selector_matches(const struct wtwm_client_identity *identity,
		const char *selector, unsigned int pass) {
	const char *value = NULL;
	if (identity->name != NULL || identity->resource_name != NULL ||
			identity->resource_class != NULL) {
		if (pass == 0) value = identity->name;
		else if (pass == 1) value = identity->resource_name;
		else if (pass == 2) value = identity->resource_class;
	} else {
		if (pass == 0) value = identity->title;
		else if (pass == 1) value = identity->app_id;
	}
	return value != NULL && strcmp(value, selector) == 0;
}

static const char *configured_icon_bitmap(const struct toplevel *toplevel) {
	struct wtwm_client_identity identity = toplevel_identity(toplevel);
	for (unsigned int pass = 0; pass < 3; ++pass)
		for (size_t i = 0; i < toplevel->server->config.icon_count; ++i)
			if (icon_selector_matches(&identity,
					toplevel->server->config.icons[i].window_name, pass))
				return toplevel->server->config.icons[i].bitmap;
	return NULL;
}

static bool create_icon_scene(struct toplevel *toplevel) {
	if (toplevel->icon_tree != NULL) return true;
	float border[4], background[4], foreground[4];
	configured_color(toplevel->server, "IconBorderColor", "black", toplevel,
		border);
	configured_color(toplevel->server, "IconBackground", "white", toplevel,
		background);
	configured_color(toplevel->server, "IconForeground", "black", toplevel,
		foreground);
	const char *label = toplevel->icon_name != NULL &&
		toplevel->icon_name[0] != '\0' ? toplevel->icon_name :
		toplevel_title(toplevel);
	int text_width = 0;
	int text_height = 0;
	struct wlr_buffer *text = wtwm_render_text(label,
		toplevel->server->config.icon_font, foreground, &text_width, &text_height);
	struct wtwm_xbm bitmap;
	wtwm_xbm_init(&bitmap);
	const char *bitmap_name = configured_icon_bitmap(toplevel);
	bool has_bitmap = false;
	bool has_client_bitmap = false;
	bool has_wm_hints_bitmap = false;
	strcpy(toplevel->icon_source, "none");
	if (toplevel->server->config.force_icons && bitmap_name != NULL &&
			load_visual_xbm(toplevel->server, bitmap_name, &bitmap)) {
		has_bitmap = true;
		strcpy(toplevel->icon_source, "configured");
	}
	bool has_client_icon_window = !has_bitmap &&
		toplevel->wm_hints_icon_window_width > 0 &&
		toplevel->wm_hints_icon_window_height > 0;
	if (has_client_icon_window) {
		strcpy(toplevel->icon_source, "icon_window");
		toplevel->icon_width = (int)toplevel->wm_hints_icon_window_width;
		toplevel->icon_height = (int)toplevel->wm_hints_icon_window_height;
		toplevel->icon_tree = wlr_scene_tree_create(toplevel->server->view_tree);
		if (toplevel->icon_tree == NULL) {
			if (text != NULL) wlr_buffer_drop(text);
			wtwm_xbm_finish(&bitmap);
			return false;
		}
		toplevel->icon_tree->node.data = toplevel;
		toplevel->icon_background = wlr_scene_rect_create(toplevel->icon_tree,
			toplevel->icon_width, toplevel->icon_height, background);
		if (toplevel->icon_background == NULL) {
			wlr_scene_node_destroy(&toplevel->icon_tree->node);
			toplevel->icon_tree = NULL;
			if (text != NULL) wlr_buffer_drop(text);
			wtwm_xbm_finish(&bitmap);
			return false;
		}
		struct wlr_buffer *image = NULL;
		if (toplevel->wm_hints_icon_bits != NULL)
			image = wtwm_render_pattern((int)toplevel->wm_hints_icon_width,
				(int)toplevel->wm_hints_icon_height,
				toplevel->wm_hints_icon_bits, toplevel->wm_hints_icon_width,
				toplevel->wm_hints_icon_height, foreground, background);
		else if (toplevel->net_wm_icon_pixels != NULL)
			image = wtwm_render_argb_icon((int)toplevel->net_wm_icon_width,
				(int)toplevel->net_wm_icon_height,
				toplevel->net_wm_icon_pixels);
		if (image != NULL) {
			toplevel->icon_bitmap = wlr_scene_buffer_create(toplevel->icon_tree,
				image);
			if (toplevel->icon_bitmap != NULL)
				wlr_scene_buffer_set_dest_size(toplevel->icon_bitmap,
					toplevel->icon_width, toplevel->icon_height);
			wlr_buffer_drop(image);
		}
		if (text != NULL) wlr_buffer_drop(text);
		wtwm_xbm_finish(&bitmap);
		wlr_scene_node_set_enabled(&toplevel->icon_tree->node, false);
		return true;
	}
	if (!has_bitmap && toplevel->wm_hints_icon_bits != NULL) {
		has_wm_hints_bitmap = true;
		strcpy(toplevel->icon_source, "wm_hints");
	}
	if (!has_bitmap && !has_wm_hints_bitmap &&
			toplevel->net_wm_icon_pixels != NULL) {
		has_client_bitmap = true;
		strcpy(toplevel->icon_source, "client");
	}
	if (!has_bitmap && !has_wm_hints_bitmap && !has_client_bitmap &&
			bitmap_name != NULL &&
			load_visual_xbm(toplevel->server, bitmap_name, &bitmap)) {
		has_bitmap = true;
		strcpy(toplevel->icon_source, "configured");
	}
	if (!has_bitmap && !has_wm_hints_bitmap && !has_client_bitmap &&
			toplevel->server->config.unknown_icon[0] != '\0' &&
			load_visual_xbm(toplevel->server,
				toplevel->server->config.unknown_icon, &bitmap)) {
		has_bitmap = true;
		strcpy(toplevel->icon_source, "unknown");
	}
	int bitmap_width = has_wm_hints_bitmap ?
		(int)toplevel->wm_hints_icon_width :
		(has_client_bitmap ? (int)toplevel->net_wm_icon_width :
		(has_bitmap ? (int)bitmap.width : 0));
	int bitmap_height = has_wm_hints_bitmap ?
		(int)toplevel->wm_hints_icon_height :
		(has_client_bitmap ? (int)toplevel->net_wm_icon_height :
		(has_bitmap ? (int)bitmap.height : 0));
	int inner_width = text_width + 6;
	if (inner_width < bitmap_width) inner_width = bitmap_width;
	if (inner_width < 1) inner_width = 1;
	int font_height = 1;
	int font_ascent = 1;
	(void)wtwm_measure_font_metrics(toplevel->server->config.icon_font,
		&font_height, &font_ascent);
	if (font_height < 1) font_height = text_height > 0 ? text_height : 1;
	int inner_height = bitmap_height + font_height + 4;
	int border_width = toplevel->server->config.icon_border_width;
	if (border_width < 0) border_width = 0;
	toplevel->icon_width = inner_width + 2 * border_width;
	toplevel->icon_height = inner_height + 2 * border_width;
	toplevel->icon_tree = wlr_scene_tree_create(toplevel->server->view_tree);
	if (toplevel->icon_tree == NULL) {
		if (text != NULL) wlr_buffer_drop(text);
		wtwm_xbm_finish(&bitmap);
		return false;
	}
	toplevel->icon_tree->node.data = toplevel;
	toplevel->icon_border = wlr_scene_rect_create(toplevel->icon_tree,
		toplevel->icon_width, toplevel->icon_height, border);
	toplevel->icon_background = wlr_scene_rect_create(toplevel->icon_tree,
		inner_width, inner_height, background);
	if (toplevel->icon_border == NULL || toplevel->icon_background == NULL) {
		wlr_scene_node_destroy(&toplevel->icon_tree->node);
		toplevel->icon_tree = NULL;
		if (text != NULL) wlr_buffer_drop(text);
		wtwm_xbm_finish(&bitmap);
		return false;
	}
	wlr_scene_node_set_position(&toplevel->icon_background->node, border_width,
		border_width);
	if (has_bitmap || has_wm_hints_bitmap || has_client_bitmap) {
		struct wlr_buffer *image = has_wm_hints_bitmap ?
			wtwm_render_pattern(bitmap_width, bitmap_height,
				toplevel->wm_hints_icon_bits,
				toplevel->wm_hints_icon_width,
				toplevel->wm_hints_icon_height, foreground, background) :
			(has_client_bitmap ?
			wtwm_render_argb_icon(bitmap_width, bitmap_height,
				toplevel->net_wm_icon_pixels) :
			wtwm_render_pattern(bitmap_width, bitmap_height,
				bitmap.data, bitmap.width, bitmap.height, foreground, background));
		if (image != NULL) {
			toplevel->icon_bitmap = wlr_scene_buffer_create(toplevel->icon_tree,
				image);
			if (toplevel->icon_bitmap != NULL)
				wlr_scene_node_set_position(&toplevel->icon_bitmap->node,
					border_width + (inner_width - bitmap_width) / 2, border_width);
			wlr_buffer_drop(image);
		}
	}
	if (text != NULL) {
		toplevel->icon_text = wlr_scene_buffer_create(toplevel->icon_tree, text);
		if (toplevel->icon_text != NULL)
			wlr_scene_node_set_position(&toplevel->icon_text->node,
				border_width + (inner_width - text_width) / 2,
				border_width + bitmap_height + font_height - font_ascent);
		wlr_buffer_drop(text);
	}
	wtwm_xbm_finish(&bitmap);
	wlr_scene_node_set_enabled(&toplevel->icon_tree->node, false);
	return true;
}

static void destroy_icon_scene(struct toplevel *toplevel) {
	if (toplevel->icon_region_allocated && toplevel->server->icon_layout != NULL)
		(void)wtwm_icon_layout_release(toplevel->server->icon_layout,
			toplevel->icon_identity);
	toplevel->icon_region_allocated = false;
	if (toplevel->icon_tree != NULL)
		wlr_scene_node_destroy(&toplevel->icon_tree->node);
	toplevel->icon_tree = NULL;
	toplevel->icon_border = NULL;
	toplevel->icon_background = NULL;
	toplevel->icon_bitmap = NULL;
	toplevel->icon_text = NULL;
}

static void place_toplevel_icon(struct toplevel *toplevel, int fallback_x,
		int fallback_y, bool use_fallback) {
	if (toplevel->xwayland != NULL && toplevel->xwayland->hints != NULL &&
			(toplevel->xwayland->hints->flags &
			XCB_ICCCM_WM_HINT_ICON_POSITION) != 0) {
		toplevel->icon_x = toplevel->xwayland->hints->icon_x;
		toplevel->icon_y = toplevel->xwayland->hints->icon_y;
		toplevel->icon_moved = false;
	} else if (toplevel->icon_moved) {
		int64_t center_x = (int64_t)toplevel->icon_x + toplevel->icon_width / 2;
		int64_t center_y = (int64_t)toplevel->icon_y + toplevel->icon_height / 2;
		bool inside = center_x >= INT_MIN && center_x <= INT_MAX &&
			center_y >= INT_MIN && center_y <= INT_MAX &&
			wtwm_icon_layout_contains_point(toplevel->server->icon_layout,
				(int)center_x, (int)center_y);
		if (inside) {
			struct wtwm_icon_layout_placement placement;
			if (wtwm_icon_layout_allocate(toplevel->server->icon_layout,
					toplevel->icon_identity, toplevel->icon_width,
					toplevel->icon_height, &placement) == WTWM_ICON_LAYOUT_OK) {
				toplevel->icon_region_allocated = true;
				toplevel->icon_moved = false;
				toplevel->icon_x = placement.x;
				toplevel->icon_y = placement.y;
			}
		}
	} else {
		if (toplevel->server->icon_layout != NULL) {
			struct wtwm_icon_layout_placement placement;
			if (wtwm_icon_layout_allocate(toplevel->server->icon_layout,
					toplevel->icon_identity, toplevel->icon_width,
					toplevel->icon_height, &placement) == WTWM_ICON_LAYOUT_OK) {
				toplevel->icon_region_allocated = true;
				toplevel->icon_x = placement.x;
				toplevel->icon_y = placement.y;
			} else if (use_fallback) {
				toplevel->icon_x = fallback_x;
				toplevel->icon_y = fallback_y;
			}
		} else if (use_fallback) {
			toplevel->icon_x = fallback_x;
			toplevel->icon_y = fallback_y;
		}
	}
	struct wlr_box layout = {0};
	wlr_output_layout_get_box(toplevel->server->output_layout, NULL, &layout);
	if (layout.width > 0 && layout.height > 0) {
		if (use_fallback) {
			(void)wtwm_icon_reference_clamp(layout.x, layout.y, layout.width,
				layout.height, toplevel->icon_width, toplevel->icon_height,
				&toplevel->icon_x, &toplevel->icon_y);
		} else {
			int64_t right = (int64_t)layout.x + layout.width;
			int64_t bottom = (int64_t)layout.y + layout.height;
			int64_t max_x = right - toplevel->icon_width;
			int64_t max_y = bottom - toplevel->icon_height;
			if (max_x < layout.x) max_x = layout.x;
			if (max_y < layout.y) max_y = layout.y;
			if ((int64_t)toplevel->icon_x < layout.x)
				toplevel->icon_x = layout.x;
			else if ((int64_t)toplevel->icon_x > max_x)
				toplevel->icon_x = (int)max_x;
			if ((int64_t)toplevel->icon_y < layout.y)
				toplevel->icon_y = layout.y;
			else if ((int64_t)toplevel->icon_y > max_y)
				toplevel->icon_y = (int)max_y;
		}
	}
	wlr_scene_node_set_position(&toplevel->icon_tree->node,
		toplevel->icon_x, toplevel->icon_y);
}

static void rebuild_icon_layout(struct server *server) {
	struct toplevel *toplevel;
	wl_list_for_each(toplevel, &server->toplevels, link)
		toplevel->icon_region_allocated = false;
	wtwm_icon_layout_destroy(server->icon_layout);
	server->icon_layout = NULL;
	if (server->config.icon_region_count == 0) return;
	struct wlr_box layout = {0};
	wlr_output_layout_get_box(server->output_layout, NULL, &layout);
	if (layout.width <= 0 || layout.height <= 0) return;
	struct wtwm_icon_layout_region *regions = calloc(
		server->config.icon_region_count, sizeof(*regions));
	if (regions == NULL) return;
	size_t count = 0;
	for (size_t i = 0; i < server->config.icon_region_count; ++i) {
		struct wtwm_icon_layout_region region;
		if (!wtwm_icon_layout_region_from_config(&server->config.icon_regions[i],
				layout.width, layout.height, &region)) {
			wlr_log(WLR_ERROR, "invalid IconRegion geometry '%s'",
				server->config.icon_regions[i].geometry);
			continue;
		}
		region.x += layout.x;
		region.y += layout.y;
		regions[count++] = region;
	}
	server->icon_layout = wtwm_icon_layout_create(regions, count);
	free(regions);
	if (server->icon_layout == NULL) return;
	wl_list_for_each(toplevel, &server->toplevels, link) {
		if (!toplevel->iconified || toplevel->icon_tree == NULL) continue;
		place_toplevel_icon(toplevel, toplevel->icon_x, toplevel->icon_y, false);
	}
}

static void refresh_toplevel_icon(struct toplevel *toplevel) {
	bool recreate = toplevel->icon_tree != NULL;
	bool visible = toplevel->mapped && toplevel->tree != NULL &&
		toplevel->iconified && !toplevel->iconify_by_unmapping;
	if (!recreate && !visible) return;
	destroy_icon_scene(toplevel);
	if (!visible || !create_icon_scene(toplevel)) return;
	place_toplevel_icon(toplevel, toplevel->icon_x, toplevel->icon_y, false);
	wlr_scene_node_set_enabled(&toplevel->icon_tree->node, true);
}

static void icon_animation_outline(struct icon_animation *animation,
		const struct wtwm_interaction_box *box) {
	int width = box->width > 0 ? box->width : 1;
	int height = box->height > 0 ? box->height : 1;
	wlr_scene_rect_set_size(animation->top, width, 1);
	wlr_scene_rect_set_size(animation->bottom, width, 1);
	wlr_scene_rect_set_size(animation->left, 1, height);
	wlr_scene_rect_set_size(animation->right, 1, height);
	wlr_scene_node_set_position(&animation->top->node, box->x, box->y);
	wlr_scene_node_set_position(&animation->bottom->node,
		box->x, box->y + height - 1);
	wlr_scene_node_set_position(&animation->left->node, box->x, box->y);
	wlr_scene_node_set_position(&animation->right->node,
		box->x + width - 1, box->y);
}

static void finish_icon_animation(struct server *server) {
	if (server->icon_animation.timer != NULL)
		wl_event_source_remove(server->icon_animation.timer);
	if (server->icon_animation.tree != NULL)
		wlr_scene_node_destroy(&server->icon_animation.tree->node);
	memset(&server->icon_animation, 0, sizeof(server->icon_animation));
}

static int icon_animation_tick(void *data) {
	struct server *server = data;
	struct icon_animation *animation = &server->icon_animation;
	if (animation->tree == NULL || animation->steps == 0) return 0;
	if (animation->step < animation->steps) ++animation->step;
	int numerator = (int)animation->step;
	int denominator = (int)animation->steps;
	struct wtwm_interaction_box box = {
		.x = animation->from.x +
			(animation->to.x - animation->from.x) * numerator / denominator,
		.y = animation->from.y +
			(animation->to.y - animation->from.y) * numerator / denominator,
		.width = animation->from.width +
			(animation->to.width - animation->from.width) * numerator / denominator,
		.height = animation->from.height +
			(animation->to.height - animation->from.height) * numerator / denominator,
	};
	icon_animation_outline(animation, &box);
	if (animation->step == animation->steps) {
		finish_icon_animation(server);
		return 0;
	}
	wl_event_source_timer_update(animation->timer, (int)animation->interval_ms);
	return 0;
}

static void start_icon_animation(struct toplevel *toplevel, bool iconifying,
		const struct wtwm_interaction_box *window_box,
		const struct wtwm_interaction_box *icon_box) {
	struct server *server = toplevel->server;
	if (!server->config.zoom || server->config.zoom_count <= 0 ||
			icon_box == NULL) return;
	finish_icon_animation(server);
	struct icon_animation *animation = &server->icon_animation;
	animation->steps = (unsigned)server->config.zoom_count;
	animation->from = iconifying ? *window_box : *icon_box;
	animation->to = iconifying ? *icon_box : *window_box;
	animation->interval_ms = 16;
#ifdef WTWM_TEST_CONTROL
	if (server->test_control.animation_ms > 0) {
		animation->interval_ms = server->test_control.animation_ms /
			animation->steps;
		if (animation->interval_ms == 0) animation->interval_ms = 1;
	}
#endif
	animation->tree = wlr_scene_tree_create(server->overlay_tree);
	if (animation->tree == NULL) return;
	float color[4];
	configured_color(server, "DefaultForeground", "black", NULL, color);
	animation->top = wlr_scene_rect_create(animation->tree, 1, 1, color);
	animation->bottom = wlr_scene_rect_create(animation->tree, 1, 1, color);
	animation->left = wlr_scene_rect_create(animation->tree, 1, 1, color);
	animation->right = wlr_scene_rect_create(animation->tree, 1, 1, color);
	if (animation->top == NULL || animation->bottom == NULL ||
			animation->left == NULL || animation->right == NULL) {
		finish_icon_animation(server);
		return;
	}
	icon_animation_outline(animation, &animation->from);
	animation->timer = wl_event_loop_add_timer(
		wl_display_get_event_loop(server->display), icon_animation_tick, server);
	if (animation->timer == NULL) {
		finish_icon_animation(server);
		return;
	}
	wl_event_source_timer_update(animation->timer, (int)animation->interval_ms);
	test_trace_toplevel_event(toplevel, "animation", "icon");
}

static struct wlr_scene_node *toplevel_visible_node(struct toplevel *toplevel) {
	return toplevel->iconified && toplevel->icon_tree != NULL ?
		&toplevel->icon_tree->node : &toplevel->tree->node;
}

static void sync_toplevel_scene_stack(struct toplevel *toplevel) {
	struct wlr_scene_node *node = toplevel_visible_node(toplevel);
	if (toplevel->link.prev == &toplevel->server->toplevels) {
		wlr_scene_node_raise_to_top(node);
		return;
	}
	struct toplevel *above = wl_container_of(toplevel->link.prev, above, link);
	wlr_scene_node_place_below(node, toplevel_visible_node(above));
}

static void set_toplevel_iconified_one(struct toplevel *toplevel, bool iconified,
		bool group_member, int fallback_x, int fallback_y) {
	if (toplevel == NULL || !toplevel->mapped) return;
	if (toplevel->iconified == iconified) {
		if (group_member && iconified && toplevel->icon_tree != NULL)
			wlr_scene_node_set_enabled(&toplevel->icon_tree->node, false);
		return;
	}
	bool show_icon = !group_member && (!toplevel->iconify_by_unmapping ||
		icon_manager_transient(toplevel));
	bool had_icon = toplevel->icon_tree != NULL;
	if (iconified && show_icon &&
			!create_icon_scene(toplevel)) return;
	if (iconified && show_icon && toplevel->icon_tree != NULL)
		place_toplevel_icon(toplevel, fallback_x, fallback_y, !had_icon);
	if (iconified && toplevel->server->focus == toplevel) {
		toplevel->server->focus_root = true;
		clear_keyboard_focus(toplevel->server);
	}
	struct wtwm_frame_geometry geometry;
	toplevel_geometry(toplevel, &geometry);
	struct wtwm_interaction_box window_box = {
		.x = toplevel->tree->node.x,
		.y = toplevel->tree->node.y,
		.width = geometry.outer_width,
		.height = geometry.outer_height,
	};
	struct wtwm_interaction_box icon_box = {
		.x = toplevel->icon_x,
		.y = toplevel->icon_y,
		.width = toplevel->icon_width,
		.height = toplevel->icon_height,
	};
	if (!group_member)
		start_icon_animation(toplevel, iconified, &window_box,
			show_icon && toplevel->icon_tree != NULL ? &icon_box : NULL);
	toplevel->iconified = iconified;
	wlr_scene_node_set_enabled(&toplevel->tree->node, !iconified);
	if (toplevel->icon_tree != NULL)
		wlr_scene_node_set_enabled(&toplevel->icon_tree->node,
			iconified && show_icon);
	if (!iconified && toplevel->icon_region_allocated &&
			toplevel->server->icon_layout != NULL) {
		(void)wtwm_icon_layout_release(toplevel->server->icon_layout,
			toplevel->icon_identity);
		toplevel->icon_region_allocated = false;
	}
	sync_toplevel_scene_stack(toplevel);
	suspend_toplevel(toplevel, iconified);
	/* Hidden scene nodes do not receive output frame callbacks.  Complete the
	 * pending Xwayland callback when minimizing so one iconified client cannot
	 * stall surface creation and updates for unrelated X11 windows. */
	if (iconified && toplevel->xwayland != NULL)
		finish_surface_frame(toplevel->xwayland->surface);
	refresh_icon_managers(toplevel->server);
	test_trace_toplevel_event(toplevel,
		iconified ? "iconify" : "deiconify", "icon");
}

static bool toplevel_is_transient_for(const struct toplevel *child,
		const struct toplevel *owner) {
	if (child == owner) return false;
	if (child->xwayland != NULL && owner->xwayland != NULL)
		return child->xwayland->parent == owner->xwayland;
	if (child->xdg != NULL && owner->xdg != NULL)
		return child->xdg->parent == owner->xdg;
	return false;
}

static void set_toplevel_iconified_at(struct toplevel *toplevel, bool iconified,
		int fallback_x, int fallback_y) {
	if (toplevel == NULL) return;
	struct toplevel *child;
	if (iconified) {
		wl_list_for_each(child, &toplevel->server->toplevels, link)
			if (toplevel_is_transient_for(child, toplevel))
				set_toplevel_iconified_one(child, true, true,
					fallback_x, fallback_y);
		set_toplevel_iconified_one(toplevel, true, false,
			fallback_x, fallback_y);
	} else {
		set_toplevel_iconified_one(toplevel, false, false,
			fallback_x, fallback_y);
		wl_list_for_each(child, &toplevel->server->toplevels, link)
			if (toplevel_is_transient_for(child, toplevel))
				set_toplevel_iconified_one(child, false, true,
					fallback_x, fallback_y);
	}
}

static void set_toplevel_iconified(struct toplevel *toplevel, bool iconified) {
	set_toplevel_iconified_at(toplevel, iconified, 0, 0);
}

static void set_focused_marker(struct server *server, struct toplevel *focused) {
	(void)focused;
	struct toplevel *item;
	wl_list_for_each(item, &server->toplevels, link) {
		if (item->focus_mark != NULL) update_decoration(item);
	}
}

static int toplevel_content_x(const struct toplevel *toplevel) {
	struct wtwm_frame_geometry geometry;
	toplevel_geometry(toplevel, &geometry);
	return geometry.content_x;
}

static int toplevel_content_y(const struct toplevel *toplevel) {
	struct wtwm_frame_geometry geometry;
	toplevel_geometry(toplevel, &geometry);
	return geometry.content_y;
}

static void constrain_toplevel_size(struct toplevel *toplevel,
		int *width, int *height) {
	struct wtwm_size_hints constraints = {0};
	int limit = WTWM_CLIENT_SIZE_MAX;
	if (toplevel->xwayland != NULL && toplevel->xwayland->size_hints != NULL) {
		xcb_size_hints_t *hints = toplevel->xwayland->size_hints;
		if ((hints->flags & XCB_ICCCM_SIZE_HINT_P_MIN_SIZE) != 0)
			constraints.flags |= WTWM_SIZE_HINT_MIN;
		if ((hints->flags & XCB_ICCCM_SIZE_HINT_P_MAX_SIZE) != 0)
			constraints.flags |= WTWM_SIZE_HINT_MAX;
		if ((hints->flags & XCB_ICCCM_SIZE_HINT_BASE_SIZE) != 0)
			constraints.flags |= WTWM_SIZE_HINT_BASE;
		if ((hints->flags & XCB_ICCCM_SIZE_HINT_P_RESIZE_INC) != 0)
			constraints.flags |= WTWM_SIZE_HINT_INCREMENT;
		if ((hints->flags & XCB_ICCCM_SIZE_HINT_P_ASPECT) != 0)
			constraints.flags |= WTWM_SIZE_HINT_ASPECT;
		constraints.min_width = hints->min_width;
		constraints.min_height = hints->min_height;
		constraints.max_width = hints->max_width;
		constraints.max_height = hints->max_height;
		constraints.base_width = hints->base_width;
		constraints.base_height = hints->base_height;
		constraints.width_increment = hints->width_inc;
		constraints.height_increment = hints->height_inc;
		constraints.min_aspect_x = hints->min_aspect_num;
		constraints.min_aspect_y = hints->min_aspect_den;
		constraints.max_aspect_x = hints->max_aspect_num;
		constraints.max_aspect_y = hints->max_aspect_den;
	} else if (toplevel->xdg != NULL) {
		if (toplevel->xdg->current.min_width > 0 ||
				toplevel->xdg->current.min_height > 0)
			constraints.flags |= WTWM_SIZE_HINT_MIN;
		if (toplevel->xdg->current.max_width > 0 ||
				toplevel->xdg->current.max_height > 0)
			constraints.flags |= WTWM_SIZE_HINT_MAX;
		constraints.min_width = toplevel->xdg->current.min_width > 0 ?
			toplevel->xdg->current.min_width : 1;
		constraints.min_height = toplevel->xdg->current.min_height > 0 ?
			toplevel->xdg->current.min_height : 1;
		constraints.max_width = toplevel->xdg->current.max_width > 0 ?
			toplevel->xdg->current.max_width : limit;
		constraints.max_height = toplevel->xdg->current.max_height > 0 ?
			toplevel->xdg->current.max_height : limit;
	}
	wtwm_constrain_size(&constraints, limit, limit, width, height);
	(void)sanitize_toplevel_client_size(toplevel, "size_constraints",
		*width, *height, width, height);
}

static void configure_xwayland_frame(struct toplevel *toplevel,
		int frame_x, int frame_y, int width, int height) {
	(void)sanitize_toplevel_client_size(toplevel, "xwayland_configure",
		width, height, &width, &height);
	toplevel->width = width;
	toplevel->height = height;
	if (toplevel->tree != NULL) {
		wlr_scene_node_set_position(&toplevel->tree->node, frame_x, frame_y);
		if (!toplevel->xwayland->override_redirect) {
			toplevel->frame_x = frame_x;
			toplevel->frame_y = frame_y;
			toplevel->frame_positioned = true;
		}
	}
	int client_x = frame_x + toplevel_content_x(toplevel);
	int client_y = frame_y + toplevel_content_y(toplevel);
	if (client_x < INT16_MIN) client_x = INT16_MIN;
	if (client_x > INT16_MAX) client_x = INT16_MAX;
	if (client_y < INT16_MIN) client_y = INT16_MIN;
	if (client_y > INT16_MAX) client_y = INT16_MAX;
	wlr_xwayland_surface_configure(toplevel->xwayland,
		(int16_t)client_x, (int16_t)client_y, (uint16_t)width, (uint16_t)height);
#if WLR_VERSION_MAJOR > 0 || WLR_VERSION_MINOR >= 19
	/* wlroots 0.19+ schedules XWM writes for a later writable callback. Flush
	 * now so client repaint and ConfigureNotify ordering stays twm-compatible. */
	xcb_connection_t *connection = xwayland_connection(toplevel->server);
	if (connection != NULL) xcb_flush(connection);
#endif
	if (toplevel->tree != NULL && toplevel->content != NULL)
		update_decoration(toplevel);
	test_trace_toplevel_event_at(toplevel, "configure", "client",
		frame_x, frame_y, width, height);
}

static void configure_xwayland_client(struct toplevel *toplevel,
		int client_x, int client_y, int width, int height) {
	configure_xwayland_frame(toplevel,
		client_x - toplevel_content_x(toplevel),
		client_y - toplevel_content_y(toplevel), width, height);
}

static void set_toplevel_position(struct toplevel *toplevel, int x, int y) {
	int old_x = toplevel->tree->node.x;
	int old_y = toplevel->tree->node.y;
	if (toplevel->xwayland == NULL) {
		wlr_scene_node_set_position(&toplevel->tree->node, x, y);
		toplevel->frame_x = x;
		toplevel->frame_y = y;
		sync_toplevel_popups(toplevel);
	} else {
		configure_xwayland_frame(toplevel, x, y,
			toplevel->width, toplevel->height);
	}
	if (x != old_x || y != old_y)
		test_trace_toplevel_event_at(toplevel, "move", "frame",
			x, y, toplevel->width, toplevel->height);
}

static void set_toplevel_box(struct toplevel *toplevel,
		int x, int y, int width, int height) {
	int old_x = toplevel->tree->node.x;
	int old_y = toplevel->tree->node.y;
	constrain_toplevel_size(toplevel, &width, &height);
	if (toplevel->xwayland == NULL) {
		wlr_scene_node_set_position(&toplevel->tree->node, x, y);
		toplevel->frame_x = x;
		toplevel->frame_y = y;
		sync_toplevel_popups(toplevel);
		wlr_xdg_toplevel_set_size(toplevel->xdg, width, height);
	} else {
		configure_xwayland_frame(toplevel, x, y, width, height);
	}
	if (x != old_x || y != old_y)
		test_trace_toplevel_event_at(toplevel, "move", "frame",
			x, y, width, height);
	test_trace_toplevel_event_at(toplevel, "resize", "frame",
		x, y, width, height);
}

static bool xwayland_supports_protocol(const struct toplevel *toplevel,
		xcb_atom_t protocol) {
	if (toplevel->xwayland == NULL || protocol == XCB_ATOM_NONE) return false;
	for (size_t i = 0; i < toplevel->xwayland->protocols_len; ++i)
		if (toplevel->xwayland->protocols[i] == protocol) return true;
	return false;
}

static bool xwayland_input_hint_true(const struct toplevel *toplevel) {
	return toplevel->xwayland != NULL && toplevel->xwayland->hints != NULL &&
		toplevel->xwayland->hints->input;
}

static bool xwayland_accepts_input(const struct toplevel *toplevel) {
	return toplevel->xwayland != NULL &&
		(toplevel->xwayland->hints == NULL ||
		toplevel->xwayland->hints->input);
}

static void send_xwayland_take_focus(struct toplevel *toplevel, uint32_t time) {
	struct server *server = toplevel->server;
	if (!xwayland_supports_protocol(toplevel, server->atom_wm_take_focus)) return;
	xcb_connection_t *connection = xwayland_connection(server);
	if (connection == NULL) return;
	xcb_client_message_event_t event = {
		.response_type = XCB_CLIENT_MESSAGE,
		.format = 32,
		.sequence = 0,
		.window = toplevel->xwayland->window_id,
		.type = server->atom_wm_protocols,
	};
	event.data.data32[0] = server->atom_wm_take_focus;
	event.data.data32[1] = time;
	xcb_send_event(connection, false, event.window, XCB_EVENT_MASK_NO_EVENT,
		(const char *)&event);
	xcb_flush(connection);
	test_trace_toplevel_event(toplevel, "take_focus", "client");
}

static void set_xwayland_input_focus(struct server *server,
		struct toplevel *toplevel) {
	if (server->xwayland == NULL) return;
	xcb_connection_t *connection = xwayland_connection(server);
	if (connection == NULL) return;
	xcb_window_t focus = toplevel != NULL ? toplevel->xwayland->window_id :
		XCB_INPUT_FOCUS_POINTER_ROOT;
	/* Wayland input times aren't guaranteed to share the X server's timestamp
	 * domain. wlroots' XWM uses CurrentTime for the same X core request. */
	xcb_set_input_focus(connection, XCB_INPUT_FOCUS_POINTER_ROOT, focus,
		XCB_CURRENT_TIME);
	xcb_flush(connection);
}

#if WLR_VERSION_MAJOR > 0 || WLR_VERSION_MINOR >= 19
#define WTWM_XWAYLAND_WAKE_MAGIC_0 UINT32_C(0x5754574d)
#define WTWM_XWAYLAND_WAKE_MAGIC_1 UINT32_C(0x57414b45)

static void xwayland_wake_idle(void *data) {
	struct server *server = data;
	server->xwayland_wake_idle = NULL;
	if (server->xwayland == NULL) return;
	/* Use the independent text connection: flushing the XWM connection can
	 * itself read incoming events and swallow the wake it is sending. */
	xcb_connection_t *connection = server->xwayland_text_connection;
	/* Preserve best-effort operation when the optional text connection could
	 * not be opened, as before the independent-connection wake was added. */
	if (connection == NULL)
		connection = wlr_xwayland_get_xwm_connection(server->xwayland);
	if (connection == NULL) return;
	xcb_screen_iterator_t screens = xcb_setup_roots_iterator(
		xcb_get_setup(connection));
	if (screens.data == NULL) return;
	xcb_client_message_event_t event = {
		.response_type = XCB_CLIENT_MESSAGE,
		.format = 32,
		.window = screens.data->root,
		.type = XCB_ATOM_NONE,
	};
	event.data.data32[0] = WTWM_XWAYLAND_WAKE_MAGIC_0;
	event.data.data32[1] = WTWM_XWAYLAND_WAKE_MAGIC_1;
	xcb_send_event(connection, false, screens.data->root,
		XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY, (const char *)&event);
	xcb_flush(connection);
}

static void wake_xwayland_event_source(struct server *server,
		xcb_connection_t *connection) {
	if (server == NULL || connection == NULL ||
			server->xwayland_wake_idle != NULL) return;
	/* Synchronous XCB replies may read XWM events into libxcb's queue without
	 * leaving its fd readable. Send our wake after the current callbacks have
	 * finished: another reply in this dispatch could otherwise consume the
	 * wake too. Coalesce clients sharing the same XWM connection. */
	server->xwayland_wake_idle = wl_event_loop_add_idle(
		wl_display_get_event_loop(server->display), xwayland_wake_idle, server);
}
#endif

static bool sync_xwayland_input_focus(struct server *server,
		struct toplevel *toplevel) {
	if (server->xwayland_input_focus == toplevel) return false;
	/* wlroots gates X11 selection transfers on its XWM focus record.  Keep
	 * that private bookkeeping aligned only with direct X input focus; the
	 * caller immediately reasserts wtwm's exact client/PointerRoot target. */
	if (toplevel != NULL) {
		wlr_xwayland_surface_activate(toplevel->xwayland, true);
	} else if (server->xwayland_input_focus != NULL) {
		wlr_xwayland_surface_activate(
			server->xwayland_input_focus->xwayland, false);
	}
	server->xwayland_input_focus = toplevel;
	return toplevel != NULL;
}

static void suspend_toplevel(struct toplevel *toplevel, bool suspended) {
	if (toplevel->xdg != NULL)
		wlr_xdg_toplevel_set_suspended(toplevel->xdg, suspended);
	else
		wlr_xwayland_surface_set_minimized(toplevel->xwayland, suspended);
}

static void focus_toplevel(struct toplevel *toplevel, bool set_input_focus,
		bool send_take_focus, const char *context) {
	if (toplevel == NULL || toplevel->iconified || !toplevel->mapped) return;
	struct server *server = toplevel->server;
	struct wlr_surface *surface = toplevel_surface(toplevel);
	if (surface == NULL || (toplevel->xwayland != NULL &&
			toplevel->xwayland->override_redirect)) return;
	struct toplevel *old = server->focus;
	bool changed = old != toplevel;
	if (changed && old != NULL) {
		if (old->xdg != NULL) wlr_xdg_toplevel_set_activated(old->xdg, false);
		test_trace_toplevel_event(old, "unfocus", "client");
	}
	server->focus = toplevel;
	if (toplevel->xdg != NULL) wlr_xdg_toplevel_set_activated(toplevel->xdg, true);
	set_focused_marker(server, toplevel);
	bool xwm_sent_take_focus = false;
	if (set_input_focus) {
		if (toplevel->xwayland != NULL) {
			xwm_sent_take_focus = sync_xwayland_input_focus(server, toplevel);
			set_xwayland_input_focus(server, toplevel);
		} else {
			sync_xwayland_input_focus(server, NULL);
			set_xwayland_input_focus(server, NULL);
		}
		struct wlr_keyboard *keyboard = wlr_seat_get_keyboard(server->seat);
		if (server->input.keyboard_count != 0 && keyboard != NULL) {
			wlr_seat_keyboard_notify_enter(server->seat, surface, keyboard->keycodes,
				keyboard->num_keycodes, &keyboard->modifiers);
		}
	}
	if (send_take_focus && !xwm_sent_take_focus)
		send_xwayland_take_focus(toplevel, server->current_input_time_ms);
	if (changed) {
		if (strcmp(context, "client") == 0)
			test_trace_toplevel_event(toplevel, "focus", "client");
		else test_trace_toplevel_event(toplevel, "focus", context);
	}
}

static void clear_focus(struct server *server, bool clear_input_focus) {
	struct toplevel *old = server->focus;
	if (old != NULL) {
		if (old->xdg != NULL) wlr_xdg_toplevel_set_activated(old->xdg, false);
	}
	server->focus = NULL;
	if (clear_input_focus) {
		sync_xwayland_input_focus(server, NULL);
		set_xwayland_input_focus(server, NULL);
		wlr_seat_keyboard_clear_focus(server->seat);
	}
	set_focused_marker(server, NULL);
	if (old != NULL) test_trace_toplevel_event(old, "unfocus", "client");
}

static void clear_keyboard_focus(struct server *server) {
	clear_focus(server, true);
}

static void lower_toplevel(struct toplevel *toplevel) {
	if (toplevel == NULL || !toplevel->mapped) return;
	struct wlr_scene_node *node = toplevel_visible_node(toplevel);
	wlr_scene_node_lower_to_bottom(node);
	if (toplevel->xwayland != NULL && !toplevel->iconified)
		wlr_xwayland_surface_restack(toplevel->xwayland, NULL, XCB_STACK_MODE_BELOW);
	wl_list_remove(&toplevel->link);
	wl_list_insert(toplevel->server->toplevels.prev, &toplevel->link);
	if (toplevel->iconified)
		test_trace_toplevel_event(toplevel, "lower", "icon");
	else test_trace_toplevel_event(toplevel, "lower", "frame");
}

static void raise_toplevel(struct toplevel *toplevel) {
	if (toplevel == NULL || !toplevel->mapped) return;
	struct wlr_scene_node *node = toplevel_visible_node(toplevel);
	wlr_scene_node_raise_to_top(node);
	wl_list_remove(&toplevel->link);
	wl_list_insert(&toplevel->server->toplevels, &toplevel->link);
	if (toplevel->xwayland != NULL && !toplevel->iconified)
		wlr_xwayland_surface_restack(toplevel->xwayland, NULL, XCB_STACK_MODE_ABOVE);
	if (toplevel->iconified)
		test_trace_toplevel_event(toplevel, "raise", "icon");
	else test_trace_toplevel_event(toplevel, "raise", "frame");
}

static void raise_toplevel_group(struct toplevel *toplevel) {
	if (toplevel == NULL) return;
	size_t child_count = 0;
	struct toplevel *child;
	wl_list_for_each(child, &toplevel->server->toplevels, link)
		if (toplevel_is_transient_for(child, toplevel)) ++child_count;
	struct toplevel **children = child_count > 0 ?
		calloc(child_count, sizeof(*children)) : NULL;
	if (child_count > 0 && children == NULL) {
		raise_toplevel(toplevel);
		return;
	}
	size_t index = 0;
	wl_list_for_each(child, &toplevel->server->toplevels, link)
		if (toplevel_is_transient_for(child, toplevel)) children[index++] = child;
	raise_toplevel(toplevel);
	for (size_t i = 0; i < child_count; ++i) raise_toplevel(children[i]);
	free(children);
}

static struct wtwm_stack_box toplevel_stack_box(const struct toplevel *toplevel) {
	if (toplevel->iconified) return (struct wtwm_stack_box){
		.x = toplevel->icon_x,
		.y = toplevel->icon_y,
		.width = toplevel->icon_width,
		.height = toplevel->icon_height,
		.visible = toplevel->mapped && toplevel->icon_tree != NULL,
	};
	struct wtwm_frame_geometry geometry;
	toplevel_geometry(toplevel, &geometry);
	return (struct wtwm_stack_box){
		.x = toplevel->tree->node.x,
		.y = toplevel->tree->node.y,
		.width = geometry.outer_width,
		.height = geometry.outer_height,
		.visible = toplevel->mapped && !toplevel->placement_pending,
	};
}

static struct toplevel **stack_snapshot(struct server *server,
		struct wtwm_stack_box **boxes, size_t *count) {
	*boxes = NULL;
	*count = 0;
	struct toplevel *item;
	wl_list_for_each(item, &server->toplevels, link) ++*count;
	if (*count == 0) return NULL;
	struct toplevel **items = calloc(*count, sizeof(*items));
	*boxes = calloc(*count, sizeof(**boxes));
	if (items == NULL || *boxes == NULL) {
		free(items);
		free(*boxes);
		*boxes = NULL;
		*count = 0;
		return NULL;
	}
	size_t index = 0;
	wl_list_for_each(item, &server->toplevels, link) {
		items[index] = item;
		(*boxes)[index++] = toplevel_stack_box(item);
	}
	return items;
}

static void raise_lower_toplevel(struct toplevel *toplevel) {
	if (toplevel == NULL || !toplevel->mapped) return;
	struct wtwm_stack_box *boxes = NULL;
	size_t count = 0, index = 0;
	struct toplevel **items = stack_snapshot(toplevel->server, &boxes, &count);
	if (items == NULL) return;
	while (index < count && items[index] != toplevel) ++index;
	enum wtwm_stack_action action = wtwm_raise_lower_action(boxes, count, index,
		toplevel->server->last_interaction_moved);
	free(boxes);
	free(items);
	if (action == WTWM_STACK_RAISE) raise_toplevel(toplevel);
	else if (action == WTWM_STACK_LOWER) lower_toplevel(toplevel);
}

static void circulate_toplevels(struct server *server, bool up) {
	struct wtwm_stack_box *boxes = NULL;
	size_t count = 0;
	struct toplevel **items = stack_snapshot(server, &boxes, &count);
	if (items == NULL) return;
	ptrdiff_t candidate = up ? wtwm_circle_up_candidate(boxes, count) :
		wtwm_circle_down_candidate(boxes, count);
	free(boxes);
	if (candidate >= 0) {
		if (up) raise_toplevel(items[candidate]);
		else lower_toplevel(items[candidate]);
	}
	free(items);
}

static void clear_interaction_outline(struct server *server) {
	if (server->interaction.outline != NULL)
		wlr_scene_node_destroy(&server->interaction.outline->node);
	server->interaction.outline = NULL;
	memset(server->interaction.outline_lines, 0,
		sizeof(server->interaction.outline_lines));
}

static void show_interaction_outline(struct server *server) {
	struct toplevel *toplevel = server->grabbed;
	if (toplevel == NULL) return;
	struct wtwm_frame_geometry geometry;
	wtwm_frame_geometry(server->interaction.preview.width,
		server->interaction.preview.height,
		toplevel_has_frame(toplevel) ? toplevel->border_width : 0,
		toplevel->title_bar_height,
		toplevel_has_frame(toplevel) && toplevel->decorated, &geometry);
	int outer_width = server->interaction.icon_move ?
		server->interaction.preview.width : geometry.outer_width;
	int outer_height = server->interaction.icon_move ?
		server->interaction.preview.height : geometry.outer_height;
	struct wtwm_outline_layout layout;
	wtwm_outline_layout_compute(outer_width, outer_height,
		geometry.border_width,
		server->interaction.icon_move ? 0 : geometry.title_extent, &layout);
	if (server->interaction.outline == NULL) {
		float color[4] = {1.0f, 1.0f, 1.0f, 1.0f};
		server->interaction.outline = wlr_scene_tree_create(server->overlay_tree);
		if (server->interaction.outline == NULL) return;
		for (unsigned int i = 0; i < WTWM_VISUAL_OUTLINE_MAX_LINES; ++i) {
			server->interaction.outline_lines[i] = wlr_scene_rect_create(
				server->interaction.outline, 1, 1, color);
			if (server->interaction.outline_lines[i] == NULL) {
				clear_interaction_outline(server);
				return;
			}
		}
	}
	wlr_scene_node_set_position(&server->interaction.outline->node,
		server->interaction.preview.x, server->interaction.preview.y);
	for (unsigned int i = 0; i < WTWM_VISUAL_OUTLINE_MAX_LINES; ++i) {
		struct wlr_scene_rect *line = server->interaction.outline_lines[i];
		bool enabled = i < layout.line_count;
		wlr_scene_node_set_enabled(&line->node, enabled);
		if (!enabled) continue;
		const struct wtwm_visual_box *box = &layout.lines[i];
		wlr_scene_node_set_position(&line->node, box->x, box->y);
		wlr_scene_rect_set_size(line, box->width, box->height);
	}
	test_trace_toplevel_event_at(toplevel, "outline",
		server->cursor_mode == CURSOR_MOVE ? "move" : "resize",
		server->interaction.preview.x, server->interaction.preview.y,
		server->interaction.preview.width, server->interaction.preview.height);
}

static void reset_cursor(struct server *server) {
	clear_interaction_outline(server);
	server->cursor_mode = CURSOR_PASSTHROUGH;
	server->grabbed = NULL;
	memset(&server->interaction, 0, sizeof(server->interaction));
}

static uint32_t resize_edges_from_wlr(uint32_t edges) {
	uint32_t converted = WTWM_RESIZE_EDGE_NONE;
	if ((edges & WLR_EDGE_LEFT) != 0) converted |= WTWM_RESIZE_EDGE_LEFT;
	if ((edges & WLR_EDGE_RIGHT) != 0) converted |= WTWM_RESIZE_EDGE_RIGHT;
	if ((edges & WLR_EDGE_TOP) != 0) converted |= WTWM_RESIZE_EDGE_TOP;
	if ((edges & WLR_EDGE_BOTTOM) != 0) converted |= WTWM_RESIZE_EDGE_BOTTOM;
	return converted;
}

static void begin_interactive(struct toplevel *toplevel, enum cursor_mode mode,
		uint32_t edges, bool force_move, bool from_titlebar, uint32_t time_msec) {
	if (toplevel == NULL || !toplevel->mapped ||
			(toplevel->iconified && mode != CURSOR_MOVE)) return;
	struct server *server = toplevel->server;
	if (server->grabbed != NULL) return;
	struct wtwm_frame_geometry geometry;
	toplevel_geometry(toplevel, &geometry);
	int original_x = toplevel->iconified ? toplevel->icon_x :
		toplevel->tree->node.x;
	int original_y = toplevel->iconified ? toplevel->icon_y :
		toplevel->tree->node.y;
	int owner_width = toplevel->iconified ? toplevel->icon_width :
		geometry.outer_width;
	int owner_height = toplevel->iconified ? toplevel->icon_height :
		geometry.outer_height;
	struct wtwm_placement_area output_area;
	struct output *operation_output = NULL;
	if (!output_selection_for_outer(server, original_x, original_y,
			owner_width, owner_height, &output_area,
			&operation_output)) return;
	server->grabbed = toplevel;
	server->cursor_mode = mode;
	set_cursor_role(server, mode == CURSOR_MOVE ? "Move" : "Resize");
	server->last_interaction_moved = false;
	server->interaction = (struct interaction_session){
		.original = {
			.x = original_x,
			.y = original_y,
			.width = toplevel->iconified ? toplevel->icon_width : toplevel->width,
			.height = toplevel->iconified ? toplevel->icon_height : toplevel->height,
		},
		.preview = {
			.x = original_x,
			.y = original_y,
			.width = toplevel->iconified ? toplevel->icon_width : toplevel->width,
			.height = toplevel->iconified ? toplevel->icon_height : toplevel->height,
		},
		.pointer_start_x = server->cursor->x,
		.pointer_start_y = server->cursor->y,
		.force_move = force_move,
		.opaque_move = mode == CURSOR_MOVE && server->config.opaque_move,
		.started = server->config.move_delta <= 0,
		.intent = INTERACTION_DRAG,
		.icon_move = toplevel->iconified,
		.output_area_valid = true,
		.output_area = output_area,
		.output = operation_output,
		.required_button = server->dispatch_pointer_button,
		.required_button_valid = server->dispatch_pointer_button_valid,
	};
	if (mode == CURSOR_MOVE) {
		uint32_t elapsed = time_msec - server->last_move_time_ms;
		if (wtwm_constrained_move_entry(server->config.constrained_move_time,
				elapsed)) {
			server->interaction.constrained_move = true;
			server->interaction.constrained_axis = WTWM_AXIS_NONE;
			double center_x = server->interaction.original.x +
				(toplevel->iconified ? server->interaction.original.width / 2.0 :
				geometry.border_width + geometry.frame_width / 2.0);
			double center_y = server->interaction.original.y +
				(toplevel->iconified ? server->interaction.original.height / 2.0 :
				geometry.border_width + geometry.frame_height / 2.0);
			wlr_cursor_warp_closest(server->cursor, NULL, center_x, center_y);
		} else {
			server->interaction.constrained_axis = WTWM_AXIS_NONE;
		}
		server->last_move_time_ms = time_msec;
		server->interaction.grab_x = server->cursor->x -
			server->interaction.original.x;
		server->interaction.grab_y = server->cursor->y -
			server->interaction.original.y;
		if (!server->interaction.opaque_move && server->interaction.started)
			show_interaction_outline(server);
		return;
	}
	server->interaction.resize_edges = resize_edges_from_wlr(edges);
	if (server->interaction.resize_edges == WTWM_RESIZE_EDGE_NONE &&
			server->config.auto_relative_resize) {
		server->interaction.resize_edges = wtwm_auto_relative_resize_edges(
			geometry.frame_width, geometry.frame_height, geometry.title_extent,
			(int)server->cursor->x - (server->interaction.original.x +
				geometry.border_width),
			(int)server->cursor->y - (server->interaction.original.y +
				geometry.border_width), from_titlebar);
	}
	double inner_left = server->interaction.original.x + geometry.border_width;
	double inner_top = server->interaction.original.y + geometry.border_width;
	double edge_x = (server->interaction.resize_edges & WTWM_RESIZE_EDGE_LEFT) != 0 ?
		inner_left : inner_left + geometry.frame_width;
	double edge_y = (server->interaction.resize_edges & WTWM_RESIZE_EDGE_TOP) != 0 ?
		inner_top : inner_top + geometry.frame_height;
	server->interaction.resize_offset_x = server->cursor->x - edge_x;
	server->interaction.resize_offset_y = server->cursor->y - edge_y;
	show_interaction_outline(server);
}

static void begin_menu_position(struct toplevel *toplevel, bool force_move,
		uint32_t time_msec) {
	begin_interactive(toplevel, CURSOR_MOVE, 0, force_move, false, time_msec);
	if (toplevel == NULL || toplevel->server->grabbed != toplevel) return;
	struct server *server = toplevel->server;
	struct wtwm_frame_geometry geometry;
	toplevel_geometry(toplevel, &geometry);
	int width = server->interaction.icon_move ?
		server->interaction.original.width : geometry.frame_width;
	int height = server->interaction.icon_move ?
		server->interaction.original.height : geometry.frame_height;
	double center_x = server->interaction.original.x + width / 2.0;
	double center_y = server->interaction.original.y + height / 2.0;
	wlr_cursor_warp_closest(server->cursor, NULL, center_x, center_y);
	set_cursor_role(server, "Move");
	server->interaction.intent = INTERACTION_MENU_POSITION;
	server->interaction.required_button = 0;
	server->interaction.required_button_valid = false;
	server->interaction.pointer_start_x = server->cursor->x;
	server->interaction.pointer_start_y = server->cursor->y;
	server->interaction.grab_x = width / 2.0;
	server->interaction.grab_y = height / 2.0;
	server->interaction.started = server->config.move_delta <= 0;
	server->interaction.moved = false;
	server->interaction.preview = server->interaction.original;
	if (!server->interaction.opaque_move && server->interaction.started)
		show_interaction_outline(server);
}

static void finish_interactive(struct server *server, bool aborted) {
	struct toplevel *toplevel = server->grabbed;
	if (toplevel == NULL) return;
	if (server->interaction.intent == INTERACTION_INITIAL_POSITION ||
			server->interaction.intent == INTERACTION_INITIAL_CONFIRM ||
			server->interaction.intent == INTERACTION_INITIAL_RESIZE) {
		if (aborted) cancel_initial_placement(toplevel);
		else finish_initial_placement(server);
		return;
	}
	struct interaction_session interaction = server->interaction;
	enum cursor_mode mode = server->cursor_mode;
	clear_interaction_outline(server);
	if (aborted) {
		if (mode == CURSOR_MOVE && interaction.opaque_move) {
			if (interaction.icon_move) {
				toplevel->icon_x = interaction.original.x;
				toplevel->icon_y = interaction.original.y;
				wlr_scene_node_set_position(&toplevel->icon_tree->node,
					toplevel->icon_x, toplevel->icon_y);
			} else {
				set_toplevel_position(toplevel,
					interaction.original.x, interaction.original.y);
			}
		}
		test_trace_toplevel_event_at(toplevel, "abort",
			mode == CURSOR_MOVE ? "move" : "resize",
			interaction.original.x, interaction.original.y,
			interaction.original.width, interaction.original.height);
	} else if (mode == CURSOR_MOVE) {
		if (!interaction.opaque_move && interaction.started) {
			if (interaction.icon_move) {
				toplevel->icon_x = interaction.preview.x;
				toplevel->icon_y = interaction.preview.y;
				wlr_scene_node_set_position(&toplevel->icon_tree->node,
					toplevel->icon_x, toplevel->icon_y);
			} else {
				set_toplevel_position(toplevel,
					interaction.preview.x, interaction.preview.y);
			}
			if (!server->config.no_raise_on_move) raise_toplevel(toplevel);
		}
		if (interaction.icon_move && interaction.moved)
			toplevel->icon_moved = true;
		test_trace_toplevel_event_at(toplevel, "commit", "move",
			interaction.preview.x, interaction.preview.y,
			interaction.preview.width, interaction.preview.height);
	} else {
		set_toplevel_box(toplevel,
			interaction.preview.x, interaction.preview.y,
			interaction.preview.width, interaction.preview.height);
		if (!server->config.no_raise_on_resize) raise_toplevel(toplevel);
		test_trace_toplevel_event_at(toplevel, "commit", "resize",
			interaction.preview.x, interaction.preview.y,
			interaction.preview.width, interaction.preview.height);
	}
	server->last_interaction_moved = aborted ? false : interaction.moved;
	reset_cursor(server);
	resume_action_continuation(server);
}

static bool spawn_command(const char *command) {
	struct wtwm_command_plan plan;
	enum wtwm_command_result result = wtwm_command_plan_create(command, &plan);
	if (result == WTWM_COMMAND_EMPTY) return true;
	if (result != WTWM_COMMAND_OK) {
		wlr_log(WLR_ERROR, "cannot execute command: %s",
			wtwm_command_result_message(result));
		return false;
	}
	pid_t intermediate = fork();
	if (intermediate < 0) {
		wlr_log_errno(WLR_ERROR, "%s", "failed to fork command launcher");
		wtwm_command_plan_destroy(&plan);
		return false;
	}
	if (intermediate == 0) {
		pid_t child = fork();
		if (child < 0) _exit(EXIT_FAILURE);
		if (child == 0) {
			if (plan.mode == WTWM_COMMAND_DIRECT)
				execvp(plan.argv[0], plan.argv);
			else
				execl("/bin/sh", "/bin/sh", "-c", plan.command, (void *)NULL);
			_exit(127);
		}
		_exit(EXIT_SUCCESS);
	}
	wtwm_command_plan_destroy(&plan);

	int status;
	while (waitpid(intermediate, &status, 0) < 0) {
		if (errno == EINTR) continue;
		wlr_log_errno(WLR_ERROR, "%s", "failed to reap command launcher");
		return false;
	}
	if (!WIFEXITED(status) || WEXITSTATUS(status) != EXIT_SUCCESS) {
		wlr_log(WLR_ERROR, "%s", "failed to launch command");
		return false;
	}
	return true;
}

static bool publish_activation_environment(const struct server *server) {
	const char *managed = getenv("WTWM_MANAGED_SESSION");
	if (managed == NULL || strcmp(managed, "1") != 0) return true;
	char *with_display[] = {
		"dbus-update-activation-environment",
		"--systemd",
		"WAYLAND_DISPLAY",
		"DISPLAY",
		"XDG_CURRENT_DESKTOP",
		"XDG_SESSION_DESKTOP",
		"XDG_SESSION_TYPE",
		NULL,
	};
	char *without_display[] = {
		"dbus-update-activation-environment",
		"--systemd",
		"WAYLAND_DISPLAY",
		"XDG_CURRENT_DESKTOP",
		"XDG_SESSION_DESKTOP",
		"XDG_SESSION_TYPE",
		NULL,
	};
	char **arguments = server->xwayland_display_exported ?
		with_display : without_display;

	pid_t child = fork();
	if (child < 0) {
		wlr_log_errno(WLR_ERROR, "%s",
			"failed to fork activation-environment publisher");
		return false;
	}
	if (child == 0) {
		execvp(arguments[0], arguments);
		_exit(errno == ENOENT ? 127 : 126);
	}
	int status;
	while (waitpid(child, &status, 0) < 0) {
		if (errno == EINTR) continue;
		wlr_log_errno(WLR_ERROR, "%s",
			"failed to reap activation-environment publisher");
		return false;
	}
	if (!WIFEXITED(status) || WEXITSTATUS(status) != EXIT_SUCCESS) {
		wlr_log(WLR_ERROR,
			"dbus-update-activation-environment failed with status %d",
			WIFEXITED(status) ? WEXITSTATUS(status) : -1);
		return false;
	}
	return true;
}

static void hide_menu(struct server *server) {
	struct menu_view current = server->menu;
	while (current.tree != NULL) {
		wlr_scene_node_destroy(&current.tree->node);
		free(current.rows);
		struct menu_view *parent = current.parent;
		if (parent == NULL) break;
		current = *parent;
		free(parent);
	}
	memset(&server->menu, 0, sizeof(server->menu));
	server->menu.selected = -1;
}

static bool pop_menu(struct server *server) {
	struct menu_view *parent = server->menu.parent;
	if (parent == NULL) return false;
	if (server->menu.tree != NULL)
		wlr_scene_node_destroy(&server->menu.tree->node);
	free(server->menu.rows);
	server->menu = *parent;
	free(parent);
	return true;
}

static unsigned menu_depth(const struct menu_view *menu) {
	unsigned depth = menu->tree != NULL ? 1 : 0;
	for (const struct menu_view *parent = menu->parent; parent != NULL;
			parent = parent->parent) ++depth;
	return depth;
}

static void menu_palettes(struct server *server, const struct wtwm_menu *menu,
		struct menu_row_palette *palettes) {
	struct wtwm_color normal_foreground = configured_color_result(server,
		"MenuForeground", "black", NULL);
	struct wtwm_color normal_background = configured_color_result(server,
		"MenuBackground", "white", NULL);
	struct wtwm_color title_foreground = configured_color_result(server,
		"MenuTitleForeground", "black", NULL);
	struct wtwm_color title_background = configured_color_result(server,
		"MenuTitleBackground", "white", NULL);
	bool root_highlight = server->color_mode == WTWM_COLOR_MODE_COLOR &&
		menu->foreground[0] != '\0';
	struct wtwm_color root_highlight_foreground = root_highlight ?
		color_result(server, menu->foreground) : (struct wtwm_color){0, 0, 0};
	struct wtwm_color root_highlight_background = root_highlight ?
		color_result(server, menu->background) : (struct wtwm_color){0, 0, 0};
	for (size_t i = 0; i < menu->item_count; ++i) {
		bool title = menu->items[i].action.type == WTWM_ACTION_TITLE;
		bool user = server->color_mode == WTWM_COLOR_MODE_COLOR &&
			menu->items[i].foreground[0] != '\0';
		palettes[i].foreground = user ?
			color_result(server, menu->items[i].foreground) :
			(title ? title_foreground : normal_foreground);
		palettes[i].background = user ?
			color_result(server, menu->items[i].background) :
			(title ? title_background : normal_background);
		palettes[i].highlight_foreground = root_highlight ?
			root_highlight_foreground : palettes[i].background;
		palettes[i].highlight_background = root_highlight ?
			root_highlight_background : palettes[i].foreground;
		palettes[i].user_colors = user;
	}
	if (server->color_mode != WTWM_COLOR_MODE_COLOR ||
			!server->config.interpolate_menu_colors) return;
	for (size_t start = 0; start < menu->item_count;) {
		while (start < menu->item_count && !palettes[start].user_colors) ++start;
		if (start == menu->item_count) break;
		size_t end = start + 1;
		while (end < menu->item_count && !palettes[end].user_colors) ++end;
		if (end == menu->item_count) break;
		unsigned steps = (unsigned)(end - start);
		for (size_t i = start + 1; i < end; ++i) {
			unsigned index = (unsigned)(i - start);
			palettes[i].foreground = wtwm_color_interpolate(
				palettes[start].foreground, palettes[end].foreground,
				index, steps);
			palettes[i].background = wtwm_color_interpolate(
				palettes[start].background, palettes[end].background,
				index, steps);
			palettes[i].highlight_background = palettes[i].foreground;
			palettes[i].highlight_foreground = palettes[i].background;
			palettes[i].user_colors = true;
		}
		start = end;
	}
}

static bool build_windows_menu(struct server *server) {
	free(server->windows_menu.items);
	free(server->windows_menu_targets);
	memset(&server->windows_menu, 0, sizeof(server->windows_menu));
	server->windows_menu_targets = NULL;
	size_t count = 0;
	struct toplevel *item;
	wl_list_for_each_reverse(item, &server->toplevels, link)
		if (item->mapped && !item->placement_pending) ++count;
	server->windows_menu.items = calloc(count + 1,
		sizeof(*server->windows_menu.items));
	server->windows_menu_targets = calloc(count + 1,
		sizeof(*server->windows_menu_targets));
	if (server->windows_menu.items == NULL ||
			server->windows_menu_targets == NULL) {
		free(server->windows_menu.items);
		free(server->windows_menu_targets);
		memset(&server->windows_menu, 0, sizeof(server->windows_menu));
		server->windows_menu_targets = NULL;
		return false;
	}
	(void)snprintf(server->windows_menu.name, sizeof(server->windows_menu.name),
		"%s", "TwmWindows");
	(void)snprintf(server->windows_menu.items[0].label,
		sizeof(server->windows_menu.items[0].label), "%s", "Twm Windows");
	server->windows_menu.items[0].action.type = WTWM_ACTION_TITLE;
	size_t index = 1;
	wl_list_for_each_reverse(item, &server->toplevels, link) {
		if (!item->mapped || item->placement_pending) continue;
		(void)snprintf(server->windows_menu.items[index].label,
			sizeof(server->windows_menu.items[index].label), "%s",
			toplevel_title(item));
		server->windows_menu.items[index].action.type = WTWM_ACTION_NOP;
		server->windows_menu_targets[index] = item;
		++index;
	}
	server->windows_menu.item_count = count + 1;
	return true;
}

static void show_menu_at(struct server *server, const char *name,
		struct toplevel *target, bool submenu, int requested_x, int requested_y) {
	const struct wtwm_menu *menu = NULL;
	if (strcmp(name, "TwmWindows") == 0 && build_windows_menu(server)) {
		menu = &server->windows_menu;
	} else {
		for (size_t i = 0; i < server->config.menu_count; ++i) {
			if (strcmp(server->config.menus[i].name, name) == 0) {
				menu = &server->config.menus[i];
				break;
			}
		}
	}
	if (menu == NULL || menu->item_count == 0) {
		wlr_log(WLR_ERROR, "menu '%s' is not defined", name);
		return;
	}
	if (submenu && (server->menu.tree == NULL || menu_depth(&server->menu) >= 10))
		return;
	struct wtwm_placement_area output_area;
	struct output *menu_output = NULL;
	bool have_output = submenu ? true : (target != NULL ?
		output_selection_for_toplevel(target, target->iconified,
			&output_area, &menu_output) :
		output_selection_for_point(server, (int)server->cursor->x,
			(int)server->cursor->y, &output_area, &menu_output));
	if (submenu) {
		output_area = server->menu.output_area;
		menu_output = server->menu.output;
	}
	if (!have_output || output_area.width <= 0 || output_area.height <= 0) return;
	int *widths = calloc(menu->item_count, sizeof(*widths));
	int *heights = calloc(menu->item_count, sizeof(*heights));
	struct menu_row_palette *palettes = calloc(menu->item_count,
		sizeof(*palettes));
	if (widths == NULL || heights == NULL || palettes == NULL) {
		free(widths); free(heights); free(palettes); return;
	}
	menu_palettes(server, menu, palettes);
	int content_width = 1;
	bool has_pull_entry = false;
	for (size_t i = 0; i < menu->item_count; ++i) {
		float color[4];
		wtwm_color_to_float(&palettes[i].foreground, color);
		struct wlr_buffer *measure = wtwm_render_text(menu->items[i].label,
			server->config.menu_font, color, &widths[i], &heights[i]);
		if (measure != NULL) wlr_buffer_drop(measure);
		if (widths[i] > content_width) content_width = widths[i];
		if (menu->items[i].action.type == WTWM_ACTION_MENU)
			has_pull_entry = true;
	}
	int font_height = 1;
	int font_ascent = 1;
	(void)wtwm_measure_font_metrics(server->config.menu_font, &font_height,
		&font_ascent);
	struct wtwm_visual_config visual = wtwm_visual_config_defaults();
	visual.menu_border_width = server->config.menu_border_width;
	visual.menu_shadows = !server->config.no_menu_shadows;
	struct wtwm_menu_layout layout;
	wtwm_menu_layout_compute(&visual, font_height, font_ascent, content_width,
		(unsigned int)menu->item_count, has_pull_entry, &layout);
	float border[4], shadow[4];
	configured_color(server, "MenuBorderColor", "black", NULL, border);
	configured_color(server, "MenuShadowColor", "black", NULL, shadow);
	struct wlr_scene_tree *tree = wlr_scene_tree_create(server->menu_tree);
	if (tree == NULL) {
		free(widths); free(heights); free(palettes); return;
	}
	if (layout.shadow_visible) {
		struct wlr_scene_rect *shadow_rect = wlr_scene_rect_create(tree,
			layout.shadow.width, layout.shadow.height, shadow);
		if (shadow_rect != NULL) wlr_scene_node_set_position(&shadow_rect->node,
			layout.shadow.x, layout.shadow.y);
	}
	wlr_scene_rect_create(tree, layout.outer.width, layout.outer.height, border);
	struct menu_row_view *rows = calloc(menu->item_count, sizeof(*rows));
	if (rows == NULL) {
		wlr_scene_node_destroy(&tree->node);
		free(widths); free(heights); free(palettes); return;
	}
	for (size_t i = 0; i < menu->item_count; ++i) {
		struct wtwm_visual_box row_box;
		(void)wtwm_menu_row_box(&layout, (unsigned int)i, &row_box);
		float normal_background[4], highlight_background[4];
		float normal_foreground[4], highlight_foreground[4];
		wtwm_color_to_float(&palettes[i].background, normal_background);
		wtwm_color_to_float(&palettes[i].highlight_background,
			highlight_background);
		wtwm_color_to_float(&palettes[i].foreground, normal_foreground);
		wtwm_color_to_float(&palettes[i].highlight_foreground,
			highlight_foreground);
		rows[i].normal_background = wlr_scene_rect_create(tree, row_box.width,
			row_box.height, normal_background);
		rows[i].highlight_background = wlr_scene_rect_create(tree, row_box.width,
			row_box.height, highlight_background);
		if (rows[i].normal_background != NULL)
			wlr_scene_node_set_position(&rows[i].normal_background->node,
				row_box.x, row_box.y);
		if (rows[i].highlight_background != NULL) {
			wlr_scene_node_set_position(&rows[i].highlight_background->node,
				row_box.x, row_box.y);
			wlr_scene_node_set_enabled(&rows[i].highlight_background->node, false);
		}
		struct wlr_buffer *normal = wtwm_render_text(menu->items[i].label,
			server->config.menu_font, normal_foreground, &widths[i], &heights[i]);
		int highlight_width = 0;
		int highlight_height = 0;
		struct wlr_buffer *highlight = wtwm_render_text(menu->items[i].label,
			server->config.menu_font, highlight_foreground, &highlight_width,
			&highlight_height);
		int text_x = 0;
		int baseline = 0;
		(void)wtwm_menu_text_origin(&layout, (unsigned int)i, widths[i],
			menu->items[i].action.type == WTWM_ACTION_TITLE, &text_x, &baseline);
		if (normal != NULL) {
			rows[i].normal_text = wlr_scene_buffer_create(tree, normal);
			if (rows[i].normal_text != NULL)
				wlr_scene_node_set_position(&rows[i].normal_text->node, text_x,
					baseline - font_ascent);
			wlr_buffer_drop(normal);
		}
		if (highlight != NULL) {
			rows[i].highlight_text = wlr_scene_buffer_create(tree, highlight);
			if (rows[i].highlight_text != NULL) {
				wlr_scene_node_set_position(&rows[i].highlight_text->node, text_x,
					baseline - font_ascent);
				wlr_scene_node_set_enabled(&rows[i].highlight_text->node, false);
			}
			wlr_buffer_drop(highlight);
		}
		if (menu->items[i].action.type == WTWM_ACTION_TITLE) {
			rows[i].separator_bottom = wlr_scene_rect_create(tree,
				row_box.width, 1, normal_foreground);
			if (rows[i].separator_bottom != NULL)
				wlr_scene_node_set_position(&rows[i].separator_bottom->node,
					row_box.x, row_box.y + row_box.height - 1);
			if (i != 0) {
				rows[i].separator_top = wlr_scene_rect_create(tree,
					row_box.width, 1, normal_foreground);
				if (rows[i].separator_top != NULL)
					wlr_scene_node_set_position(&rows[i].separator_top->node,
						row_box.x, row_box.y);
			}
		}
		if (menu->items[i].action.type == WTWM_ACTION_MENU) {
			int pull_size = font_height > 0 ? font_height : 1;
			int pull_width = 0;
			struct wlr_buffer *pull = wtwm_render_menu_icon(pull_size,
				normal_foreground, &pull_width);
			struct wlr_buffer *pull_hi = wtwm_render_menu_icon(pull_size,
				highlight_foreground, &pull_width);
			int pull_x = 0;
			int pull_y = 0;
			(void)wtwm_menu_pull_origin(&layout, (unsigned int)i, pull_width,
				&pull_x, &pull_y);
			if (pull != NULL) {
				rows[i].pull_normal = wlr_scene_buffer_create(tree, pull);
				if (rows[i].pull_normal != NULL)
					wlr_scene_node_set_position(&rows[i].pull_normal->node,
						pull_x, pull_y);
				wlr_buffer_drop(pull);
			}
			if (pull_hi != NULL) {
				rows[i].pull_highlight = wlr_scene_buffer_create(tree, pull_hi);
				if (rows[i].pull_highlight != NULL) {
					wlr_scene_node_set_position(&rows[i].pull_highlight->node,
						pull_x, pull_y);
					wlr_scene_node_set_enabled(&rows[i].pull_highlight->node, false);
				}
				wlr_buffer_drop(pull_hi);
			}
		}
	}
	free(widths); free(heights); free(palettes);
	int anchor_x = submenu ? requested_x : (int)server->cursor->x;
	int anchor_y = submenu ? requested_y : (int)server->cursor->y;
	int menu_x = 0;
	int menu_y = 0;
	(void)wtwm_menu_popup_origin(&layout, submenu, anchor_x, anchor_y,
		&menu_x, &menu_y);
	int64_t output_right = (int64_t)output_area.x + output_area.width;
	int64_t output_bottom = (int64_t)output_area.y + output_area.height;
	if ((int64_t)menu_x + layout.outer.width > output_right) {
		int64_t clipped = output_right - layout.outer.width;
		menu_x = clipped < INT_MIN ? INT_MIN :
			(clipped > INT_MAX ? INT_MAX : (int)clipped);
	}
	if ((int64_t)menu_y + layout.outer.height > output_bottom) {
		int64_t clipped = output_bottom - layout.outer.height;
		menu_y = clipped < INT_MIN ? INT_MIN :
			(clipped > INT_MAX ? INT_MAX : (int)clipped);
	}
	if (menu_x < output_area.x) menu_x = output_area.x;
	if (menu_y < output_area.y) menu_y = output_area.y;
	struct menu_view *parent = NULL;
	if (submenu) {
		parent = malloc(sizeof(*parent));
		if (parent == NULL) {
			wlr_scene_node_destroy(&tree->node);
			free(rows);
			return;
		}
		*parent = server->menu;
		if (parent->selected >= 0 &&
				(size_t)parent->selected < parent->row_count) {
			struct menu_row_view *row = &parent->rows[parent->selected];
			if (row->normal_background != NULL)
				wlr_scene_node_set_enabled(&row->normal_background->node, true);
			if (row->highlight_background != NULL)
				wlr_scene_node_set_enabled(&row->highlight_background->node, false);
			if (row->normal_text != NULL)
				wlr_scene_node_set_enabled(&row->normal_text->node, true);
			if (row->highlight_text != NULL)
				wlr_scene_node_set_enabled(&row->highlight_text->node, false);
			if (row->pull_normal != NULL)
				wlr_scene_node_set_enabled(&row->pull_normal->node, true);
			if (row->pull_highlight != NULL)
				wlr_scene_node_set_enabled(&row->pull_highlight->node, false);
			parent->selected = -1;
		}
	} else {
		hide_menu(server);
	}
	server->menu = (struct menu_view){
		.parent = parent,
		.tree = tree,
		.rows = rows,
		.row_count = menu->item_count,
		.definition = menu,
		.target = target,
		.x = menu_x,
		.y = menu_y,
		.width = layout.outer.width,
		.height = layout.outer.height,
		.row_height = layout.row_height,
		.selected = -1,
		.output_area = output_area,
		.output = menu_output,
	};
	wlr_scene_node_set_position(&tree->node, server->menu.x, server->menu.y);
}

static void show_menu(struct server *server, const char *name,
		struct toplevel *target) {
	show_menu_at(server, name, target, false, 0, 0);
}

static bool menu_contains(const struct menu_view *menu, double x, double y) {
	return menu->tree != NULL && x >= menu->x && x < menu->x + menu->width &&
		y >= menu->y && y < menu->y + menu->height;
}

static int menu_item_at(struct server *server) {
	if (server->menu.tree == NULL) return -1;
	int border = server->config.menu_border_width;
	if (border < 0) border = 0;
	int x = (int)server->cursor->x - server->menu.x;
	int y = (int)server->cursor->y - server->menu.y - border;
	if (x < border || x >= server->menu.width - border || y < 0) return -1;
	int item = y / server->menu.row_height;
	return item >= 0 && (size_t)item < server->menu.definition->item_count ? item : -1;
}

static void update_menu_selection(struct server *server) {
	int selected = menu_item_at(server);
	if (selected >= 0 && server->menu.definition->items[selected].action.type ==
			WTWM_ACTION_TITLE) selected = -1;
	for (size_t i = 0; i < server->menu.row_count; ++i) {
		bool active = selected >= 0 && (size_t)selected == i;
		struct menu_row_view *row = &server->menu.rows[i];
		if (row->normal_background != NULL)
			wlr_scene_node_set_enabled(&row->normal_background->node, !active);
		if (row->highlight_background != NULL)
			wlr_scene_node_set_enabled(&row->highlight_background->node, active);
		if (row->normal_text != NULL)
			wlr_scene_node_set_enabled(&row->normal_text->node, !active);
		if (row->highlight_text != NULL)
			wlr_scene_node_set_enabled(&row->highlight_text->node, active);
		if (row->pull_normal != NULL)
			wlr_scene_node_set_enabled(&row->pull_normal->node, !active);
		if (row->pull_highlight != NULL)
			wlr_scene_node_set_enabled(&row->pull_highlight->node, active);
	}
	server->menu.selected = selected;
	if (selected >= 0 &&
			server->menu.definition->items[selected].action.type == WTWM_ACTION_MENU &&
			server->cursor->x >= server->menu.x + server->menu.width / 2.0) {
		const struct wtwm_action *pull =
			&server->menu.definition->items[selected].action;
		int border = server->config.menu_border_width;
		if (border < 0) border = 0;
		int content_width = server->menu.width - 2 * border;
		if (content_width < 1) content_width = 1;
		show_menu_at(server, pull->argument, server->menu.target, true,
			server->menu.x + content_width / 2,
			server->menu.y + selected * server->menu.row_height);
	}
}

static bool xwayland_supports_delete(struct toplevel *toplevel) {
	if (toplevel->xwayland == NULL ||
			toplevel->server->atom_wm_delete_window == XCB_ATOM_NONE) return false;
	for (size_t i = 0; i < toplevel->xwayland->protocols_len; ++i) {
		if (toplevel->xwayland->protocols[i] ==
				toplevel->server->atom_wm_delete_window) return true;
	}
	return false;
}

static bool ring_bell(struct server *server) {
	if (server->xwayland == NULL) return false;
	xcb_connection_t *connection =
		xwayland_connection(server);
	if (connection == NULL) return false;
	xcb_bell(connection, 0);
	xcb_flush(connection);
	return true;
}

static void delete_toplevel(struct toplevel *toplevel) {
	if (toplevel->xdg != NULL) {
		wlr_xdg_toplevel_send_close(toplevel->xdg);
		return;
	}
	if (!xwayland_supports_delete(toplevel)) {
		wlr_log(WLR_INFO, "X11 window 0x%08" PRIx32
			" does not advertise WM_DELETE_WINDOW", toplevel->xwayland->window_id);
		(void)ring_bell(toplevel->server);
		return;
	}
	xcb_connection_t *connection =
		xwayland_connection(toplevel->server);
	if (connection == NULL) return;
	xcb_client_message_event_t event = {
		.response_type = XCB_CLIENT_MESSAGE,
		.format = 32,
		.sequence = 0,
		.window = toplevel->xwayland->window_id,
		.type = toplevel->server->atom_wm_protocols,
	};
	event.data.data32[0] = toplevel->server->atom_wm_delete_window;
	event.data.data32[1] = XCB_CURRENT_TIME;
	xcb_send_event(connection, false, toplevel->xwayland->window_id,
		XCB_EVENT_MASK_NO_EVENT, (const char *)&event);
	xcb_flush(connection);
}

static void destroy_toplevel_client(struct toplevel *toplevel) {
	if (toplevel->xdg != NULL) {
		wlr_xdg_toplevel_send_close(toplevel->xdg);
		return;
	}
	xcb_connection_t *connection =
		xwayland_connection(toplevel->server);
	if (connection == NULL) return;
	xcb_kill_client(connection, toplevel->xwayland->window_id);
	xcb_flush(connection);
}

static const struct wtwm_function *find_function(struct server *server,
		const char *name) {
	for (size_t i = 0; i < server->config.function_count; ++i) {
		if (strcmp(server->config.functions[i].name, name) == 0)
			return &server->config.functions[i];
	}
	return NULL;
}

static void execute_action(struct server *server, struct toplevel *toplevel,
		const struct wtwm_action *action, uint32_t context);

static bool push_action_frame(struct action_continuation *continuation,
		const struct wtwm_function *function) {
	if (function == NULL || continuation->frame_count == 9) return false;
	continuation->frames[continuation->frame_count++] = (struct action_frame){
		.actions = function->actions,
		.count = function->action_count,
	};
	return true;
}

static void resume_action_continuation(struct server *server) {
	struct action_continuation *continuation = &server->continuation;
	while (continuation->active && continuation->frame_count != 0) {
		struct action_frame *frame =
			&continuation->frames[continuation->frame_count - 1];
		if (frame->next == frame->count) {
			--continuation->frame_count;
			continue;
		}
		const struct wtwm_action *action = &frame->actions[frame->next++];
		if (action->type == WTWM_ACTION_DELTASTOP) {
			if (!wtwm_delta_stop_continues(server->last_interaction_moved)) {
				memset(continuation, 0, sizeof(*continuation));
				return;
			}
			continue;
		}
		if (action->type == WTWM_ACTION_FUNCTION) {
			(void)push_action_frame(continuation,
				find_function(server, action->argument));
			continue;
		}
		bool previous_from_key = server->action_from_key;
		server->action_from_key = continuation->from_key;
		execute_action(server, continuation->toplevel, action,
			continuation->context);
		server->action_from_key = previous_from_key;
		if (server->grabbed != NULL) return;
	}
	memset(continuation, 0, sizeof(*continuation));
}

static void start_action_function(struct server *server,
		struct toplevel *toplevel, const struct wtwm_function *function,
		uint32_t context) {
	memset(&server->continuation, 0, sizeof(server->continuation));
	server->continuation.toplevel = toplevel;
	server->continuation.context = context;
	server->continuation.from_key = server->action_from_key;
	server->continuation.active = true;
	if (!push_action_frame(&server->continuation, function)) {
		memset(&server->continuation, 0, sizeof(server->continuation));
		return;
	}
	resume_action_continuation(server);
}

static void toggle_click_focus(struct server *server, struct toplevel *toplevel) {
	if (toplevel == NULL) return;
	enum wtwm_focus_toggle_result result = wtwm_focus_toggle(server->focus_root,
		server->focus == toplevel, toplevel->iconified);
	if (result == WTWM_FOCUS_POINTER_ROOT) {
		server->focus_root = true;
		clear_keyboard_focus(server);
	} else if (result == WTWM_FOCUS_CLICK_LOCKED) {
		server->focus_root = false;
		bool input = toplevel->xwayland == NULL ||
			xwayland_accepts_input(toplevel);
		focus_toplevel(toplevel, input, false, "client");
	}
}

static bool action_needs_toplevel(enum wtwm_action_type type) {
	switch (type) {
	case WTWM_ACTION_MOVE:
	case WTWM_ACTION_FORCEMOVE:
	case WTWM_ACTION_RESIZE:
	case WTWM_ACTION_RAISE:
	case WTWM_ACTION_LOWER:
	case WTWM_ACTION_RAISELOWER:
	case WTWM_ACTION_ICONIFY:
	case WTWM_ACTION_DEICONIFY:
	case WTWM_ACTION_FOCUS:
	case WTWM_ACTION_DESTROY:
	case WTWM_ACTION_DELETE:
	case WTWM_ACTION_WINREFRESH:
	case WTWM_ACTION_ZOOM:
	case WTWM_ACTION_HORIZOOM:
	case WTWM_ACTION_FULLZOOM:
	case WTWM_ACTION_LEFTZOOM:
	case WTWM_ACTION_RIGHTZOOM:
	case WTWM_ACTION_TOPZOOM:
	case WTWM_ACTION_BOTTOMZOOM:
	case WTWM_ACTION_AUTORAISE:
	case WTWM_ACTION_IDENTIFY:
	case WTWM_ACTION_SAVEYOURSELF:
	case WTWM_ACTION_COLORMAP:
		return true;
	default:
		return false;
	}
}

static void schedule_refresh(struct server *server) {
	struct output *output;
	wl_list_for_each(output, &server->outputs, link)
		if (output->wlr->enabled && output->in_layout)
			wlr_output_schedule_frame(output->wlr);
}

static void apply_zoom(struct toplevel *toplevel,
		enum wtwm_action_type type) {
	if (toplevel == NULL) return;
	struct wtwm_placement_area area;
	if (!output_area_for_toplevel(toplevel, false, &area)) return;
	struct wtwm_frame_geometry geometry;
	toplevel_geometry(toplevel, &geometry);
	struct wtwm_interaction_box output = {
		.x = area.x,
		.y = area.y,
		.width = area.width,
		.height = area.height,
	};
	struct wtwm_interaction_box current = {
		.x = toplevel->frame_x,
		.y = toplevel->frame_y,
		.width = toplevel->width,
		.height = toplevel->height,
	};
	struct wtwm_interaction_box next = wtwm_action_zoom(type, &output,
		geometry.outer_width - toplevel->width,
		geometry.outer_height - toplevel->height, &current, &toplevel->zoom);
	constrain_toplevel_size(toplevel, &next.width, &next.height);
	set_toplevel_box(toplevel, next.x, next.y, next.width, next.height);
	if (!toplevel->server->config.no_raise_on_resize) raise_toplevel(toplevel);
	test_trace_toplevel_event_at(toplevel, "commit", "zoom", next.x, next.y,
		next.width, next.height);
}

static void warp_to_toplevel(struct server *server, struct toplevel *toplevel) {
	if (toplevel == NULL || !toplevel->mapped || toplevel->placement_pending)
		return;
	if (toplevel->iconified) {
		if (!server->config.warp_unmapped) return;
		set_toplevel_iconified(toplevel, false);
	}
	if (!server->config.no_raise_on_warp) raise_toplevel(toplevel);
	server->focus_root = false;
	focus_toplevel(toplevel, toplevel->xwayland == NULL ||
		xwayland_accepts_input(toplevel), false, "client");
	struct wtwm_frame_geometry geometry;
	toplevel_geometry(toplevel, &geometry);
	wlr_cursor_warp_closest(server->cursor, NULL,
		toplevel->frame_x + geometry.outer_width / 2.0,
		toplevel->frame_y + geometry.outer_height / 2.0);
	process_cursor_motion(server, server->current_input_time_ms);
}

static bool prefix_category_matches(const struct toplevel *toplevel,
		const char *selector, unsigned category) {
	struct wtwm_client_identity identity = toplevel_identity(toplevel);
	const char *value = category == 0 ?
		(identity.name != NULL ? identity.name : identity.title) :
		(category == 1 ? (identity.resource_name != NULL ? identity.resource_name :
		identity.app_id) : identity.resource_class);
	return value != NULL && strncmp(value, selector, strlen(selector)) == 0;
}

static void warp_to_name(struct server *server, const char *selector) {
	if (selector == NULL) return;
	for (unsigned category = 0; category < 3; ++category) {
		struct toplevel *item;
		wl_list_for_each(item, &server->toplevels, link) {
			if (prefix_category_matches(item, selector, category)) {
				warp_to_toplevel(server, item);
				return;
			}
		}
	}
}

static struct icon_manager_view *icon_manager_view_for(struct server *server,
		uint64_t identity) {
	for (size_t i = 0; i < server->icon_manager_view_count; ++i)
		if (server->icon_manager_views[i].identity == identity)
			return &server->icon_manager_views[i];
	return NULL;
}

static void activate_icon_manager_entry(struct server *server,
		uint64_t identity, bool warp) {
	const struct wtwm_icon_manager_entry *entry = wtwm_icon_manager_entry_find(
		&server->icon_managers, identity);
	if (entry == NULL) return;
	(void)wtwm_icon_manager_select(&server->icon_managers, identity);
	refresh_icon_managers(server);
	if (!warp) return;
	const struct wtwm_icon_manager_model *manager = wtwm_icon_manager_find(
		&server->icon_managers, entry->manager_identity);
	struct icon_manager_view *view = icon_manager_view_for(server,
		entry->manager_identity);
	if (manager == NULL) return;
	if (view == NULL || !manager->visible || manager->current_columns == 0) {
		struct toplevel *toplevel = icon_manager_toplevel(server, identity);
		if (toplevel == NULL) return;
		if (toplevel->iconified && toplevel->icon_tree != NULL)
			wlr_cursor_warp_closest(server->cursor, NULL,
				toplevel->icon_x + toplevel->icon_width / 2.0,
				toplevel->icon_y + toplevel->icon_height / 2.0);
		else {
			struct wtwm_frame_geometry geometry;
			toplevel_geometry(toplevel, &geometry);
			wlr_cursor_warp_closest(server->cursor, NULL,
				toplevel->frame_x + geometry.outer_width / 2.0,
				toplevel->frame_y + geometry.border_width +
					geometry.title_extent / 2.0);
		}
		process_cursor_motion(server, server->current_input_time_ms);
		return;
	}
	int cell_width = view->width / (int)manager->current_columns;
	wlr_cursor_warp_closest(server->cursor, NULL,
		view->x + (int)entry->column * cell_width + cell_width / 2.0,
		view->y + (int)entry->row * view->row_height + view->row_height / 2.0);
	process_cursor_motion(server, server->current_input_time_ms);
}

static void warp_to_icon_manager(struct server *server,
		struct toplevel *toplevel, const char *selector) {
	if (selector != NULL && selector[0] != '\0') {
		for (size_t i = 0; i < server->icon_managers.manager_count; ++i) {
			const struct wtwm_icon_manager_model *manager =
				&server->icon_managers.managers[i];
			if (!manager->visible) continue;
			for (size_t position = 0; position < manager->entry_count; ++position) {
				const struct wtwm_icon_manager_entry *entry =
					wtwm_icon_manager_entry_at(&server->icon_managers,
						manager->identity, position);
				if (entry != NULL && strncmp(entry->label, selector,
						strlen(selector)) == 0) {
					activate_icon_manager_entry(server, entry->identity, true);
					return;
				}
			}
		}
		return;
	}
	if (toplevel != NULL) {
		activate_icon_manager_entry(server, toplevel->icon_identity, true);
		return;
	}
	uint64_t identity = server->icon_managers.active_entry_identity;
	if (identity == 0) {
		const struct wtwm_icon_manager_model *manager = wtwm_icon_manager_find(
			&server->icon_managers, 1);
		if (manager != NULL) identity = manager->selected_entry_identity;
	}
	if (identity != 0) activate_icon_manager_entry(server, identity, true);
}

static uint64_t action_icon_manager_identity(struct server *server,
		const struct toplevel *toplevel) {
	if (toplevel != NULL && toplevel->icon_manager_identity != 0)
		return toplevel->icon_manager_identity;
	if (server->icon_managers.active_manager_identity != 0)
		return server->icon_managers.active_manager_identity;
	return 1;
}

static void move_icon_manager_selection(struct server *server,
		enum wtwm_action_type action) {
	uint64_t identity = 0;
	enum wtwm_icon_manager_result result = WTWM_ICON_MANAGER_INVALID;
	if (action == WTWM_ACTION_ICONMGR_NEXT)
		result = wtwm_icon_manager_next(&server->icon_managers, &identity);
	else if (action == WTWM_ACTION_ICONMGR_PREVIOUS)
		result = wtwm_icon_manager_previous(&server->icon_managers, &identity);
	else {
		enum wtwm_icon_manager_direction direction = WTWM_ICON_MANAGER_FORWARD;
		switch (action) {
		case WTWM_ACTION_ICONMGR_UP: direction = WTWM_ICON_MANAGER_UP; break;
		case WTWM_ACTION_ICONMGR_DOWN: direction = WTWM_ICON_MANAGER_DOWN; break;
		case WTWM_ACTION_ICONMGR_LEFT: direction = WTWM_ICON_MANAGER_LEFT; break;
		case WTWM_ACTION_ICONMGR_RIGHT: direction = WTWM_ICON_MANAGER_RIGHT; break;
		case WTWM_ACTION_ICONMGR_BACKWARD:
			direction = WTWM_ICON_MANAGER_BACKWARD; break;
		default: direction = WTWM_ICON_MANAGER_FORWARD; break;
		}
		result = wtwm_icon_manager_move(&server->icon_managers, direction,
			&identity);
	}
	if (result != WTWM_ICON_MANAGER_INVALID && identity != 0)
		activate_icon_manager_entry(server, identity, true);
	else if (action == WTWM_ACTION_ICONMGR_NEXT ||
			action == WTWM_ACTION_ICONMGR_PREVIOUS)
		(void)ring_bell(server);
}

static void warp_cycle(struct server *server, bool forward, bool ring_only) {
	size_t count = 0;
	struct toplevel *item;
	wl_list_for_each_reverse(item, &server->toplevels, link) {
		struct wtwm_client_identity identity = toplevel_identity(item);
		if (item->mapped && !item->placement_pending &&
				(!item->iconified || server->config.warp_unmapped) &&
				(!ring_only || wtwm_config_window_list_matches(&server->config,
				"WindowRing", &identity))) ++count;
	}
	if (count == 0) return;
	struct toplevel **items = calloc(count, sizeof(*items));
	if (items == NULL) return;
	size_t index = 0;
	int current = -1;
	wl_list_for_each_reverse(item, &server->toplevels, link) {
		struct wtwm_client_identity identity = toplevel_identity(item);
		if (!item->mapped || item->placement_pending ||
				(item->iconified && !server->config.warp_unmapped) ||
				(ring_only && !wtwm_config_window_list_matches(&server->config,
				"WindowRing", &identity))) continue;
		items[index] = item;
		if ((!ring_only && item == server->focus) ||
				(ring_only && item == server->ring_leader)) current = (int)index;
		++index;
	}
	int target = wtwm_action_cycle_index((int)count, current, forward);
	if (target >= 0) {
		warp_to_toplevel(server, items[target]);
		if (ring_only) server->ring_leader = items[target];
	}
	free(items);
}

static bool output_order_snapshot(struct server *server,
		struct wtwm_output_order **snapshot) {
	size_t count = 0;
	struct output *output;
	wl_list_for_each(output, &server->outputs, link)
		if (output->wlr->enabled && output->in_layout) ++count;
	if (!wtwm_output_order_create(count, snapshot)) return false;
	size_t index = 0;
	wl_list_for_each(output, &server->outputs, link) {
		if (!output->wlr->enabled || !output->in_layout) continue;
		if (!wtwm_output_order_set(*snapshot, index, &output->identity, output)) {
			wtwm_output_order_destroy(*snapshot);
			*snapshot = NULL;
			return false;
		}
		++index;
	}
	if (wtwm_output_order_sort(*snapshot)) return true;
	wtwm_output_order_destroy(*snapshot);
	*snapshot = NULL;
	return false;
}

#ifdef WTWM_TEST_CONTROL
static bool all_output_order_snapshot(struct server *server,
		struct wtwm_output_order **snapshot) {
	size_t count = 0;
	struct output *output;
	wl_list_for_each(output, &server->outputs, link) ++count;
	if (!wtwm_output_order_create(count, snapshot)) return false;
	size_t index = 0;
	wl_list_for_each(output, &server->outputs, link) {
		if (!wtwm_output_order_set(*snapshot, index++, &output->identity,
				output)) {
			wtwm_output_order_destroy(*snapshot);
			*snapshot = NULL;
			return false;
		}
	}
	if (wtwm_output_order_sort(*snapshot)) return true;
	wtwm_output_order_destroy(*snapshot);
	*snapshot = NULL;
	return false;
}
#endif

static bool output_area_snapshot(struct server *server,
		struct wtwm_output_order **snapshot,
		struct wtwm_placement_area **areas, size_t *count) {
	*snapshot = NULL;
	*areas = NULL;
	*count = 0;
	if (!output_order_snapshot(server, snapshot)) return false;
	*count = wtwm_output_order_count(*snapshot);
	if (*count == 0) return true;
	*areas = calloc(*count, sizeof(**areas));
	if (*areas == NULL) {
		wtwm_output_order_destroy(*snapshot);
		*snapshot = NULL;
		return false;
	}
	for (size_t i = 0; i < *count; ++i) {
		struct output *output = wtwm_output_order_at(*snapshot, i);
		struct wlr_box box = {0};
		if (output != NULL)
			wlr_output_layout_get_box(server->output_layout, output->wlr, &box);
		(*areas)[i] = (struct wtwm_placement_area){
			.x = box.x,
			.y = box.y,
			.width = box.width,
			.height = box.height,
		};
	}
	return true;
}

static void restoration_output_snapshot_finish(
		struct restoration_output_snapshot *snapshot) {
	if (snapshot == NULL) return;
	for (size_t index = 0; index < snapshot->count; ++index)
		wtwm_output_identity_finish(&snapshot->identities[index]);
	free(snapshot->identities);
	free(snapshot->outputs);
	*snapshot = (struct restoration_output_snapshot){0};
}

static bool restoration_output_snapshot_copy(
		struct restoration_output_snapshot *destination,
		const struct restoration_output_snapshot *source) {
	*destination = (struct restoration_output_snapshot){0};
	if (source->count == 0) return true;
	destination->identities = calloc(source->count,
		sizeof(destination->identities[0]));
	destination->outputs = calloc(source->count,
		sizeof(destination->outputs[0]));
	if (destination->identities == NULL || destination->outputs == NULL) {
		restoration_output_snapshot_finish(destination);
		return false;
	}
	for (size_t index = 0; index < source->count; ++index) {
		const struct wtwm_output_identity *identity =
			source->outputs[index].identity;
		if (!wtwm_output_identity_init(&destination->identities[index],
				identity->name, identity->make, identity->model,
				identity->serial, identity->announcement_ordinal)) {
			destination->count = index;
			restoration_output_snapshot_finish(destination);
			return false;
		}
		destination->count = index + 1;
		destination->outputs[index] = source->outputs[index];
		destination->outputs[index].identity =
			&destination->identities[index];
	}
	return true;
}

static bool restoration_output_snapshot_capture(struct server *server,
		struct restoration_output_snapshot *result) {
	*result = (struct restoration_output_snapshot){0};
	struct wtwm_output_order *order = NULL;
	if (!output_order_snapshot(server, &order)) return false;
	size_t count = wtwm_output_order_count(order);
	if (count == 0) {
		wtwm_output_order_destroy(order);
		return true;
	}
	result->identities = calloc(count, sizeof(result->identities[0]));
	result->outputs = calloc(count, sizeof(result->outputs[0]));
	if (result->identities == NULL || result->outputs == NULL) {
		wtwm_output_order_destroy(order);
		restoration_output_snapshot_finish(result);
		return false;
	}
	for (size_t index = 0; index < count; ++index) {
		struct output *output = wtwm_output_order_at(order, index);
		struct wlr_box box = {0};
		if (output == NULL || !wtwm_output_identity_init(
				&result->identities[index], output->identity.name,
				output->identity.make, output->identity.model,
				output->identity.serial,
				output->identity.announcement_ordinal)) {
			result->count = index;
			wtwm_output_order_destroy(order);
			restoration_output_snapshot_finish(result);
			return false;
		}
		result->count = index + 1;
		wlr_output_layout_get_box(server->output_layout, output->wlr, &box);
		if (box.width <= 0 || box.height <= 0) {
			wtwm_output_order_destroy(order);
			restoration_output_snapshot_finish(result);
			return false;
		}
		result->outputs[index] = (struct wtwm_output_restore_output){
			.identity = &result->identities[index],
			.box = {box.x, box.y, box.width, box.height},
		};
	}
	wtwm_output_order_destroy(order);
	return true;
}

static void restoration_transaction_finish(
		struct restoration_transaction *transaction) {
	if (transaction == NULL) return;
	restoration_output_snapshot_finish(&transaction->before);
	free(transaction->clients);
	free(transaction->toplevels);
	*transaction = (struct restoration_transaction){0};
}

static bool restoration_client_eligible(const struct toplevel *toplevel,
		bool pending_only) {
	if (toplevel == NULL || !toplevel->mapped || toplevel->tree == NULL ||
			toplevel->placement_pending || toplevel->placement_waiting_output ||
			(toplevel->xwayland != NULL &&
			toplevel->xwayland->override_redirect)) return false;
	return !pending_only || toplevel->restoration_pending;
}

static bool restoration_outer_box(const struct toplevel *toplevel,
		struct wtwm_restore_box *box) {
	struct wtwm_frame_geometry geometry;
	toplevel_geometry(toplevel, &geometry);
	if (geometry.outer_width <= 0 || geometry.outer_height <= 0) return false;
	*box = (struct wtwm_restore_box){
		.x = toplevel->tree->node.x,
		.y = toplevel->tree->node.y,
		.width = geometry.outer_width,
		.height = geometry.outer_height,
	};
	return true;
}

static bool restoration_zoom_saved_outer(const struct toplevel *toplevel,
		struct wtwm_restore_box *box) {
	struct wtwm_frame_geometry geometry;
	toplevel_geometry(toplevel, &geometry);
	int64_t width = (int64_t)toplevel->zoom.saved.width +
		geometry.outer_width - toplevel->width;
	int64_t height = (int64_t)toplevel->zoom.saved.height +
		geometry.outer_height - toplevel->height;
	if (width <= 0 || width > INT_MAX || height <= 0 || height > INT_MAX)
		return false;
	*box = (struct wtwm_restore_box){
		.x = toplevel->zoom.saved.x,
		.y = toplevel->zoom.saved.y,
		.width = (int)width,
		.height = (int)height,
	};
	return true;
}

static int restoration_parent_index(
		const struct restoration_transaction *transaction, size_t child) {
	for (size_t index = 0; index < transaction->client_count; ++index) {
		if (index != child && toplevel_is_transient_for(
				transaction->toplevels[child], transaction->toplevels[index]))
			return (int)index;
	}
	return -1;
}

static bool restoration_clients_capture(struct server *server,
		struct restoration_transaction *transaction, bool pending_only) {
	size_t count = 0;
	struct toplevel *toplevel;
	wl_list_for_each(toplevel, &server->toplevels, link)
		if (restoration_client_eligible(toplevel, pending_only)) ++count;
	if (count == 0) return true;
	transaction->clients = calloc(count, sizeof(transaction->clients[0]));
	transaction->toplevels = calloc(count, sizeof(transaction->toplevels[0]));
	if (transaction->clients == NULL || transaction->toplevels == NULL)
		return false;
	size_t index = 0;
	wl_list_for_each(toplevel, &server->toplevels, link) {
		if (!restoration_client_eligible(toplevel, pending_only)) continue;
		struct wtwm_output_restore_client *client =
			&transaction->clients[index];
		if (!restoration_outer_box(toplevel, &client->frame)) return false;
		client->zoomed = wtwm_action_is_zoom(toplevel->zoom.mode);
		client->zoom_restore_valid = client->zoomed;
		if (client->zoom_restore_valid &&
				!restoration_zoom_saved_outer(toplevel,
				&client->zoom_restore)) return false;
		bool icon_visible = pending_only ?
			toplevel->restoration_icon_visible :
			(toplevel->icon_tree != NULL &&
			toplevel->icon_tree->node.enabled);
		client->icon_visible = icon_visible && toplevel->icon_width > 0 &&
			toplevel->icon_height > 0;
		if (client->icon_visible) {
			client->icon = (struct wtwm_restore_box){
				.x = toplevel->icon_x,
				.y = toplevel->icon_y,
				.width = toplevel->icon_width,
				.height = toplevel->icon_height,
			};
		}
		transaction->toplevels[index++] = toplevel;
	}
	transaction->client_count = count;
	for (index = 0; index < count; ++index)
		transaction->clients[index].parent =
			restoration_parent_index(transaction, index);
	return true;
}

static bool prepare_restoration_transaction(struct server *server) {
	struct restoration_transaction *transaction = &server->restoration;
	if (transaction->prepared) return true;
	restoration_transaction_finish(transaction);
	transaction->pending_only =
		server->restoration_pending_source.count > 0;
	bool captured = transaction->pending_only ?
		restoration_output_snapshot_copy(&transaction->before,
			&server->restoration_pending_source) :
		restoration_output_snapshot_capture(server, &transaction->before);
	if (!captured || !restoration_clients_capture(server, transaction,
			transaction->pending_only)) {
		restoration_transaction_finish(transaction);
		return false;
	}
	transaction->prepared = true;
	return true;
}

static int runtime_saturate_int(int64_t value) {
	if (value < INT_MIN) return INT_MIN;
	if (value > INT_MAX) return INT_MAX;
	return (int)value;
}

static bool output_selection_for_point(struct server *server, int x, int y,
		struct wtwm_placement_area *area, struct output **output) {
	struct wtwm_output_order *snapshot = NULL;
	struct wtwm_placement_area *areas = NULL;
	size_t count = 0, selected = 0;
	if (output != NULL) *output = NULL;
	bool loaded = output_area_snapshot(server, &snapshot, &areas, &count);
	bool found = loaded && wtwm_placement_output_for_point(areas, count,
		x, y, &selected);
	if (found && area != NULL) *area = areas[selected];
	if (found && output != NULL)
		*output = wtwm_output_order_at(snapshot, selected);
	free(areas);
	wtwm_output_order_destroy(snapshot);
	return found;
}

static bool output_area_for_point(struct server *server, int x, int y,
		struct wtwm_placement_area *area) {
	return output_selection_for_point(server, x, y, area, NULL);
}

static bool output_selection_for_outer(struct server *server, int x, int y,
		int width, int height, struct wtwm_placement_area *area,
		struct output **output) {
	struct wtwm_output_order *snapshot = NULL;
	struct wtwm_placement_area *areas = NULL;
	size_t count = 0, selected = 0;
	if (output != NULL) *output = NULL;
	bool loaded = output_area_snapshot(server, &snapshot, &areas, &count);
	bool found = loaded && wtwm_placement_output_for_outer(areas, count,
		x, y, width, height, &selected);
	if (found && area != NULL) *area = areas[selected];
	if (found && output != NULL)
		*output = wtwm_output_order_at(snapshot, selected);
	free(areas);
	wtwm_output_order_destroy(snapshot);
	return found;
}

static bool output_area_for_outer(struct server *server, int x, int y,
		int width, int height, struct wtwm_placement_area *area) {
	return output_selection_for_outer(server, x, y, width, height, area, NULL);
}

static bool output_selection_for_toplevel(struct toplevel *toplevel, bool icon,
		struct wtwm_placement_area *area, struct output **output) {
	if (toplevel == NULL) return false;
	if (icon && toplevel->icon_width > 0 && toplevel->icon_height > 0)
		return output_selection_for_outer(toplevel->server, toplevel->icon_x,
			toplevel->icon_y, toplevel->icon_width, toplevel->icon_height,
			area, output);
	struct wtwm_frame_geometry geometry;
	toplevel_geometry(toplevel, &geometry);
	int x = toplevel->tree != NULL ? toplevel->tree->node.x : toplevel->frame_x;
	int y = toplevel->tree != NULL ? toplevel->tree->node.y : toplevel->frame_y;
	return output_selection_for_outer(toplevel->server, x, y,
		geometry.outer_width, geometry.outer_height, area, output);
}

static bool output_area_for_toplevel(struct toplevel *toplevel, bool icon,
		struct wtwm_placement_area *area) {
	return output_selection_for_toplevel(toplevel, icon, area, NULL);
}

static void output_local_pointer(struct server *server,
		const struct wtwm_placement_area *target, int *x, int *y) {
	struct wtwm_placement_area source;
	if (!output_area_for_point(server, *x, *y, &source)) return;
	int64_t translated_x = (int64_t)target->x + ((int64_t)*x - source.x);
	int64_t translated_y = (int64_t)target->y + ((int64_t)*y - source.y);
	int64_t max_x = (int64_t)target->x + target->width - 1;
	int64_t max_y = (int64_t)target->y + target->height - 1;
	if (translated_x < target->x) translated_x = target->x;
	if (translated_y < target->y) translated_y = target->y;
	if (translated_x > max_x) translated_x = max_x;
	if (translated_y > max_y) translated_y = max_y;
	*x = translated_x < INT_MIN ? INT_MIN :
		(translated_x > INT_MAX ? INT_MAX : (int)translated_x);
	*y = translated_y < INT_MIN ? INT_MIN :
		(translated_y > INT_MAX ? INT_MAX : (int)translated_y);
}

static void warp_to_screen(struct server *server, const char *argument) {
	struct wtwm_output_order *snapshot = NULL;
	if (!output_order_snapshot(server, &snapshot)) return;
	size_t output_count = wtwm_output_order_count(snapshot);
	if (output_count == 0 || output_count > INT_MAX) {
		wtwm_output_order_destroy(snapshot);
		return;
	}
	server->screen_warp.previous = -1;
	for (size_t index = 0; index < output_count; ++index) {
		if (wtwm_output_order_at(snapshot, index) ==
				server->screen_warp_previous_output) {
			server->screen_warp.previous = (int)index;
			break;
		}
	}
	if (server->screen_warp.previous < 0)
		server->screen_warp_previous_output = NULL;
	struct wtwm_interaction_box *boxes = calloc(output_count, sizeof(*boxes));
	if (boxes == NULL) {
		wtwm_output_order_destroy(snapshot);
		return;
	}
	int current = -1;
	for (size_t index = 0; index < output_count; ++index) {
		struct output *output = wtwm_output_order_at(snapshot, index);
		if (output == NULL) {
			free(boxes);
			wtwm_output_order_destroy(snapshot);
			return;
		}
		struct wlr_box box = {0};
		wlr_output_layout_get_box(server->output_layout, output->wlr, &box);
		boxes[index] = (struct wtwm_interaction_box){
			.x = box.x,
			.y = box.y,
			.width = box.width,
			.height = box.height,
		};
		if (current < 0 && server->cursor->x >= box.x &&
				server->cursor->x < (double)box.x + box.width &&
				server->cursor->y >= box.y &&
				server->cursor->y < (double)box.y + box.height) {
			current = (int)index;
		}
	}
	if (current < 0) {
		free(boxes);
		wtwm_output_order_destroy(snapshot);
		return;
	}
	int pointer_x = server->cursor->x <= INT_MIN ? INT_MIN :
		(server->cursor->x >= INT_MAX ? INT_MAX : (int)server->cursor->x);
	int pointer_y = server->cursor->y <= INT_MIN ? INT_MIN :
		(server->cursor->y >= INT_MAX ? INT_MAX : (int)server->cursor->y);
	struct wtwm_screen_warp_plan plan;
	if (!wtwm_action_plan_screen_warp(argument, current, (int)output_count,
			boxes, pointer_x, pointer_y, &server->screen_warp, &plan)) {
		free(boxes);
		wtwm_output_order_destroy(snapshot);
		return;
	}
	server->screen_warp_previous_output =
		wtwm_output_order_at(snapshot, (size_t)server->screen_warp.previous);
	wlr_cursor_warp_closest(server->cursor, NULL, plan.x, plan.y);
	process_cursor_motion(server, server->current_input_time_ms);
	free(boxes);
	wtwm_output_order_destroy(snapshot);
}

static bool persistable_session_toplevel(const struct toplevel *toplevel) {
	if (toplevel == NULL || !toplevel->mapped || toplevel->tree == NULL)
		return false;
	if ((toplevel->xdg != NULL && toplevel->xdg->parent != NULL) ||
			(toplevel->xwayland != NULL &&
			toplevel->xwayland->parent != NULL)) return false;
	struct wtwm_session_identity identity = session_identity(toplevel);
	if (identity.kind == WTWM_SESSION_NATIVE)
		return (identity.title != NULL && identity.title[0] != '\0') ||
			(identity.app_id != NULL && identity.app_id[0] != '\0');
	return (identity.name != NULL && identity.name[0] != '\0') ||
		(identity.resource_name != NULL && identity.resource_name[0] != '\0') ||
		(identity.resource_class != NULL && identity.resource_class[0] != '\0');
}

static bool save_compositor_session(struct server *server) {
	if (server->session_state_path == NULL) {
		wlr_log(WLR_ERROR, "%s",
			"f.saveyourself cannot resolve the session-state path");
		return false;
	}
	struct wtwm_session_state state = {.focus_root = server->focus_root};
	uint32_t stack_rank = 0;
	struct toplevel *toplevel;
	wl_list_for_each(toplevel, &server->toplevels, link) {
		if (!persistable_session_toplevel(toplevel)) continue;
		struct wtwm_session_record record = {
			.identity = session_identity(toplevel),
			.geometry = {
				.x = toplevel->tree->node.x,
				.y = toplevel->tree->node.y,
				.width = toplevel->width,
				.height = toplevel->height,
			},
			.iconified = toplevel->iconified,
			.has_manual_icon_position = toplevel->icon_moved,
			.icon_x = toplevel->icon_x,
			.icon_y = toplevel->icon_y,
			.stack_rank = stack_rank++,
			.focused = !server->focus_root && server->focus == toplevel,
			.auto_raise = toplevel->auto_raise,
			.zoom_mode = session_zoom_mode(toplevel->zoom.mode),
			.zoom_saved_geometry = {
				.x = toplevel->zoom.saved.x,
				.y = toplevel->zoom.saved.y,
				.width = toplevel->zoom.saved.width,
				.height = toplevel->zoom.saved.height,
			},
		};
		enum wtwm_session_result appended =
			wtwm_session_state_append(&state, &record);
		if (appended != WTWM_SESSION_OK) {
			wlr_log(WLR_ERROR, "f.saveyourself state snapshot failed: %s",
				wtwm_session_result_message(appended));
			wtwm_session_state_finish(&state);
			return false;
		}
	}
	char error[512];
	enum wtwm_session_result saved = wtwm_session_state_save(
		server->session_state_path, &state, error, sizeof(error));
	wtwm_session_state_finish(&state);
	if (saved != WTWM_SESSION_OK) {
		wlr_log(WLR_ERROR, "f.saveyourself state write failed: %s", error);
		return false;
	}
	wlr_log(WLR_INFO, "saved compositor-owned session state to %s",
		server->session_state_path);
	return true;
}

static bool send_save_yourself(struct toplevel *toplevel) {
	if (toplevel == NULL || toplevel->xwayland == NULL ||
			toplevel->server->atom_wm_save_yourself == XCB_ATOM_NONE ||
			!xwayland_supports_protocol(toplevel,
			toplevel->server->atom_wm_save_yourself)) return false;
	xcb_connection_t *connection = xwayland_connection(toplevel->server);
	if (connection == NULL) return false;
	xcb_client_message_event_t event = {
		.response_type = XCB_CLIENT_MESSAGE,
		.format = 32,
		.window = toplevel->xwayland->window_id,
		.type = toplevel->server->atom_wm_protocols,
	};
	event.data.data32[0] = toplevel->server->atom_wm_save_yourself;
	event.data.data32[1] = XCB_CURRENT_TIME;
	xcb_send_event(connection, false, toplevel->xwayland->window_id,
		XCB_EVENT_MASK_NO_EVENT, (const char *)&event);
	xcb_flush(connection);
	return true;
}

enum { WTWM_X11_COLORMAP_LIMIT = 4096 };

static void reset_xwayland_colormap_cache(struct toplevel *toplevel) {
	free(toplevel->colormap_windows);
	free(toplevel->colormaps);
	toplevel->colormap_windows = NULL;
	toplevel->colormaps = NULL;
	toplevel->colormap_count = 0;
	toplevel->colormap_rotation = 0;
}

static xcb_screen_t *xwayland_screen(xcb_connection_t *connection) {
	if (connection == NULL) return NULL;
	xcb_screen_iterator_t screens = xcb_setup_roots_iterator(
		xcb_get_setup(connection));
	return screens.rem == 0 ? NULL : screens.data;
}

static void log_xcb_request_error(const char *operation,
		xcb_window_t window, xcb_colormap_t colormap,
		xcb_generic_error_t *error) {
	wlr_log(WLR_ERROR,
		"%s failed for X11 window 0x%08" PRIx32
		" colormap 0x%08" PRIx32 ": X error %u request %u.%u",
		operation, window, colormap, error->error_code,
		error->major_code, error->minor_code);
}

static bool same_xwayland_colormap_cache(const struct toplevel *toplevel,
		const xcb_window_t *windows, const xcb_colormap_t *colormaps,
		size_t count) {
	return count == toplevel->colormap_count &&
		(count == 0 ||
		(memcmp(windows, toplevel->colormap_windows,
			count * sizeof(*windows)) == 0 &&
		memcmp(colormaps, toplevel->colormaps,
			count * sizeof(*colormaps)) == 0));
}

static bool read_xwayland_colormap_windows(struct toplevel *toplevel,
		xcb_connection_t *connection, xcb_window_t **windows_out,
		xcb_colormap_t **colormaps_out, size_t *count_out) {
	xcb_window_t toplevel_window = toplevel->xwayland->window_id;
	xcb_window_t property_windows[WTWM_X11_COLORMAP_LIMIT];
	size_t property_count = 0;
	bool exact_property = false;

	if (toplevel->server->atom_wm_colormap_windows != XCB_ATOM_NONE) {
		xcb_generic_error_t *error = NULL;
		xcb_get_property_reply_t *reply = xcb_get_property_reply(connection,
			xcb_get_property(connection, false, toplevel_window,
				toplevel->server->atom_wm_colormap_windows, XCB_ATOM_WINDOW,
				0, WTWM_X11_COLORMAP_LIMIT), &error);
		if (error != NULL) {
			log_xcb_request_error("read WM_COLORMAP_WINDOWS", toplevel_window,
				XCB_COLORMAP_NONE, error);
			free(error);
		} else if (reply != NULL && reply->type == XCB_ATOM_WINDOW &&
				reply->format == 32 && reply->bytes_after == 0 &&
				xcb_get_property_value_length(reply) >= 0 &&
				xcb_get_property_value_length(reply) %
					(int)sizeof(xcb_window_t) == 0) {
			property_count = (size_t)xcb_get_property_value_length(reply) /
				sizeof(xcb_window_t);
			if (property_count <= WTWM_X11_COLORMAP_LIMIT) {
				if (property_count != 0)
					memcpy(property_windows, xcb_get_property_value(reply),
						property_count * sizeof(*property_windows));
				exact_property = true;
			}
		} else if (reply != NULL && reply->bytes_after != 0) {
			wlr_log(WLR_ERROR,
				"WM_COLORMAP_WINDOWS on 0x%08" PRIx32
				" exceeds the bounded %u-window compatibility limit",
				toplevel_window, WTWM_X11_COLORMAP_LIMIT);
		}
		free(reply);
	}

	bool contains_toplevel = false;
	if (exact_property) {
		for (size_t i = 0; i < property_count; ++i) {
			if (property_windows[i] == toplevel_window) {
				contains_toplevel = true;
				break;
			}
		}
	}
	if (!exact_property || property_count == 0 ||
			(!contains_toplevel && property_count == WTWM_X11_COLORMAP_LIMIT)) {
		property_count = 0;
		contains_toplevel = false;
	}
	size_t count = property_count + (contains_toplevel ? 0 : 1);
	xcb_window_t *windows = calloc(count, sizeof(*windows));
	xcb_colormap_t *colormaps = calloc(count, sizeof(*colormaps));
	if (windows == NULL || colormaps == NULL) {
		free(windows);
		free(colormaps);
		return false;
	}
	size_t offset = contains_toplevel ? 0 : 1;
	if (!contains_toplevel) windows[0] = toplevel_window;
	if (property_count != 0)
		memcpy(windows + offset, property_windows,
			property_count * sizeof(*windows));

	size_t valid_count = 0;
	for (size_t i = 0; i < count; ++i) {
		xcb_generic_error_t *error = NULL;
		xcb_get_window_attributes_reply_t *attributes =
			xcb_get_window_attributes_reply(connection,
				xcb_get_window_attributes(connection, windows[i]), &error);
		if (error != NULL) {
			log_xcb_request_error("query colormap window", windows[i],
				XCB_COLORMAP_NONE, error);
			free(error);
		}
		if (attributes != NULL && attributes->colormap != XCB_COLORMAP_NONE) {
			windows[valid_count] = windows[i];
			colormaps[valid_count] = attributes->colormap;
			++valid_count;
		}
		free(attributes);
	}
	/* FetchWmColormapWindows retains valid entries in property order and falls
	 * back to the managed top-level when the supplied list yields none. */
	if (valid_count == 0 &&
			(count != 1 || windows[0] != toplevel_window)) {
		xcb_generic_error_t *error = NULL;
		xcb_get_window_attributes_reply_t *attributes =
			xcb_get_window_attributes_reply(connection,
				xcb_get_window_attributes(connection, toplevel_window), &error);
		if (error != NULL) {
			log_xcb_request_error("query fallback colormap window",
				toplevel_window, XCB_COLORMAP_NONE, error);
			free(error);
		}
		if (attributes != NULL && attributes->colormap != XCB_COLORMAP_NONE) {
			windows[0] = toplevel_window;
			colormaps[0] = attributes->colormap;
			valid_count = 1;
		}
		free(attributes);
	}
	if (valid_count == 0) {
		free(windows);
		free(colormaps);
		return false;
	}
	*windows_out = windows;
	*colormaps_out = colormaps;
	*count_out = valid_count;
	return true;
}

static bool refresh_xwayland_colormap_cache(struct toplevel *toplevel,
		xcb_connection_t *connection, bool force_reset) {
	xcb_window_t *windows = NULL;
	xcb_colormap_t *colormaps = NULL;
	size_t count = 0;
	if (!read_xwayland_colormap_windows(toplevel, connection, &windows,
			&colormaps, &count)) return false;
	if (same_xwayland_colormap_cache(toplevel, windows, colormaps, count)) {
		free(windows);
		free(colormaps);
		if (force_reset) toplevel->colormap_rotation = 0;
		return true;
	}
	reset_xwayland_colormap_cache(toplevel);
	toplevel->colormap_windows = windows;
	toplevel->colormaps = colormaps;
	toplevel->colormap_count = count;
	return true;
}

static bool install_xwayland_colormaps(struct toplevel *toplevel,
		xcb_connection_t *connection) {
	xcb_screen_t *screen = xwayland_screen(connection);
	if (screen == NULL || toplevel->colormap_count == 0 ||
			screen->max_installed_maps == 0) return false;
	xcb_colormap_t installed[WTWM_X11_COLORMAP_LIMIT];
	xcb_window_t installed_windows[WTWM_X11_COLORMAP_LIMIT];
	size_t selected_count = 0;
	for (size_t offset = 0; offset < toplevel->colormap_count &&
			selected_count < screen->max_installed_maps; ++offset) {
		size_t index = (toplevel->colormap_rotation + offset) %
			toplevel->colormap_count;
		xcb_colormap_t colormap = toplevel->colormaps[index];
		if (colormap == XCB_COLORMAP_NONE) continue;
		bool duplicate = false;
		for (size_t i = 0; i < selected_count; ++i)
			if (installed[i] == colormap) duplicate = true;
		if (duplicate) continue;
		installed[selected_count] = colormap;
		installed_windows[selected_count] = toplevel->colormap_windows[index];
		++selected_count;
	}
	size_t installed_count = 0;
	/* Reference InstallWindowColormaps walks the selected list in reverse
	 * index order, leaving the first rotated entry as the last request. */
	for (size_t i = selected_count; i > 0; --i) {
		xcb_colormap_t colormap = installed[i - 1];
		xcb_generic_error_t *error = xcb_request_check(connection,
			xcb_install_colormap_checked(connection, colormap));
		if (error != NULL) {
			log_xcb_request_error("install colormap",
				installed_windows[i - 1], colormap, error);
			free(error);
			continue;
		}
		++installed_count;
	}
	xcb_flush(connection);
	if (xcb_connection_has_error(connection) != 0) {
		wlr_log(WLR_ERROR, "%s",
			"f.colormap lost the XWM connection while installing colormaps");
		return false;
	}
	return installed_count != 0;
}

static void apply_colormap_action(struct server *server,
		struct toplevel *toplevel, const char *argument) {
	if (toplevel == NULL) {
		wlr_log(WLR_DEBUG, "f.colormap %s has no selected target",
			argument != NULL ? argument : "");
		return;
	}
	if (toplevel->xwayland == NULL) {
		test_trace_toplevel_event(toplevel, "colormap", "native-noop");
		wlr_log(WLR_DEBUG,
			"f.colormap %s is a no-op for native true-color Wayland; no X11 request issued",
			argument != NULL ? argument : "");
		return;
	}
	if (argument == NULL || (strcmp(argument, "next") != 0 &&
			strcmp(argument, "prev") != 0 &&
			strcmp(argument, "default") != 0)) {
		wlr_log(WLR_ERROR, "invalid f.colormap argument escaped parser: %s",
			argument != NULL ? argument : "");
		return;
	}
	if (server->xwayland == NULL ||
			server->atom_wm_colormap_windows == XCB_ATOM_NONE) return;
	xcb_connection_t *connection =
		xwayland_connection(server);
	if (connection == NULL) return;
	bool reset = strcmp(argument, "default") == 0;
	if (!refresh_xwayland_colormap_cache(toplevel, connection, reset) ||
			toplevel->colormap_count == 0) return;
	if (strcmp(argument, "next") == 0) {
		toplevel->colormap_rotation = (toplevel->colormap_rotation + 1) %
			toplevel->colormap_count;
	} else if (strcmp(argument, "prev") == 0) {
		toplevel->colormap_rotation = (toplevel->colormap_rotation +
			toplevel->colormap_count - 1) % toplevel->colormap_count;
	}
	const char *trace_context = strcmp(argument, "next") == 0 ? "x11-next" :
		strcmp(argument, "prev") == 0 ? "x11-prev" : "x11-default";
	test_trace_toplevel_event(toplevel, "colormap", trace_context);
	if (install_xwayland_colormaps(toplevel, connection)) {
		xcb_colormap_t selected =
			toplevel->colormaps[toplevel->colormap_rotation];
		wlr_log(WLR_DEBUG,
			"f.colormap %s selected X11 colormap 0x%08" PRIx32
			" for window 0x%08" PRIx32,
			argument, selected, toplevel->xwayland->window_id);
	}
}

static bool xwayland_root(struct server *server,
		xcb_connection_t **connection, xcb_window_t *root) {
	if (server->xwayland == NULL || server->atom_cut_buffer0 == XCB_ATOM_NONE)
		return false;
	*connection = xwayland_connection(server);
	if (*connection == NULL) return false;
	xcb_screen_iterator_t screens = xcb_setup_roots_iterator(
		xcb_get_setup(*connection));
	if (screens.rem == 0) return false;
	*root = screens.data->root;
	return true;
}

static bool store_cut_buffer(struct server *server, const char *bytes,
		size_t length) {
	xcb_connection_t *connection = NULL;
	xcb_window_t root = XCB_WINDOW_NONE;
	if (!xwayland_root(server, &connection, &root) || length > UINT32_MAX)
		return false;
	xcb_void_cookie_t cookie = xcb_change_property_checked(connection,
		XCB_PROP_MODE_REPLACE, root, server->atom_cut_buffer0, XCB_ATOM_STRING,
		8, (uint32_t)length, bytes);
	xcb_generic_error_t *error = xcb_request_check(connection, cookie);
	if (error != NULL) {
		free(error);
		return false;
	}
	return xcb_flush(connection) > 0;
}

static char *fetch_cut_buffer(struct server *server, size_t *length_out,
		bool *truncated_out) {
	*length_out = 0;
	*truncated_out = false;
	xcb_connection_t *connection = NULL;
	xcb_window_t root = XCB_WINDOW_NONE;
	if (!xwayland_root(server, &connection, &root)) return NULL;
	xcb_generic_error_t *error = NULL;
	xcb_get_property_reply_t *reply = xcb_get_property_reply(connection,
		xcb_get_property(connection, false, root, server->atom_cut_buffer0,
			XCB_GET_PROPERTY_TYPE_ANY, 0, 1024), &error);
	if (error != NULL) {
		free(error);
		free(reply);
		return NULL;
	}
	if (reply == NULL || reply->type != XCB_ATOM_STRING || reply->format != 8) {
		free(reply);
		return NULL;
	}
	int length = xcb_get_property_value_length(reply);
	char *value = length > 0 ? malloc((size_t)length) : NULL;
	if (value != NULL) {
		memcpy(value, xcb_get_property_value(reply), (size_t)length);
		*length_out = (size_t)length;
		*truncated_out = reply->bytes_after > 0;
	}
	free(reply);
	return value;
}

static void cut_buffer_source_send(struct wlr_data_source *wlr_source,
		const char *mime_type, int32_t descriptor) {
	(void)mime_type;
	struct cut_buffer_source *source =
		wl_container_of(wlr_source, source, source);
	size_t offset = 0;
	int write_error = 0;
	while (offset < source->length) {
		ssize_t count = write(descriptor, source->bytes + offset,
			source->length - offset);
		if (count > 0) {
			offset += (size_t)count;
			continue;
		}
		if (count < 0 && errno == EINTR) continue;
		write_error = count < 0 ? errno : EIO;
		break;
	}
	if (write_error != 0) {
		wlr_log(WLR_DEBUG, "cut-buffer clipboard send stopped after %zu of "
			"%zu bytes: %s", offset, source->length, strerror(write_error));
	}
	if (close(descriptor) < 0) {
		wlr_log_errno(WLR_DEBUG, "%s",
			"failed to close cut-buffer clipboard descriptor");
	}
}

static void cut_buffer_source_destroy(struct wlr_data_source *wlr_source) {
	struct cut_buffer_source *source =
		wl_container_of(wlr_source, source, source);
	if (source->server->cut_buffer_source == source)
		source->server->cut_buffer_source = NULL;
	free(source->bytes);
	free(source);
}

static const struct wlr_data_source_impl cut_buffer_source_impl = {
	.send = cut_buffer_source_send,
	.destroy = cut_buffer_source_destroy,
};

static bool cut_buffer_source_add_mime(struct cut_buffer_source *source,
		const char *mime_type) {
	char *copy = strdup(mime_type);
	if (copy == NULL) return false;
	char **slot = wl_array_add(&source->source.mime_types, sizeof(*slot));
	if (slot == NULL) {
		free(copy);
		return false;
	}
	*slot = copy;
	return true;
}

static struct cut_buffer_source *cut_buffer_source_create(
		struct server *server, const char *bytes, size_t length) {
	struct cut_buffer_source *source = calloc(1, sizeof(*source));
	if (source == NULL) return NULL;
	wlr_data_source_init(&source->source, &cut_buffer_source_impl);
	source->server = server;
	source->bytes = malloc(length);
	if (source->bytes == NULL ||
			!cut_buffer_source_add_mime(source, "text/plain;charset=utf-8") ||
			!cut_buffer_source_add_mime(source, "text/plain")) {
		wlr_data_source_destroy(&source->source);
		return NULL;
	}
	memcpy(source->bytes, bytes, length);
	source->length = length;
	return source;
}

static bool replace_cut_buffer(struct server *server, const char *bytes,
		size_t length) {
	if (length == 0 || server->display == NULL || server->seat == NULL)
		return false;
	char *persistent = malloc(length);
	if (persistent == NULL) return false;
	memcpy(persistent, bytes, length);
	struct cut_buffer_source *source =
		cut_buffer_source_create(server, bytes, length);
	if (source == NULL) {
		free(persistent);
		return false;
	}

	char *previous = server->cut_buffer_bytes;
	server->cut_buffer_bytes = persistent;
	server->cut_buffer_length = length;
	server->cut_buffer_source = source;
	wlr_seat_set_selection(server->seat, &source->source,
		wl_display_next_serial(server->display));
	free(previous);
	if (!store_cut_buffer(server, persistent, length)) {
		wlr_log(WLR_DEBUG, "%s",
			"cut-buffer action published CLIPBOARD without an Xwayland mirror");
	}
	return true;
}

static char *cut_buffer_filename(const char *bytes, size_t length,
		bool truncated) {
	size_t begin = 0;
	while (begin < length && isspace((unsigned char)bytes[begin])) ++begin;
	if (begin == length) return NULL;
	size_t end = begin;
	while (end < length && !isspace((unsigned char)bytes[end])) {
		if (bytes[end] == '\0') return NULL;
		++end;
	}
	if (end == length && truncated) return NULL;
	char *filename = malloc(end - begin + 1);
	if (filename == NULL) return NULL;
	memcpy(filename, bytes + begin, end - begin);
	filename[end - begin] = '\0';
	return filename;
}

static char *expand_filename(const char *name) {
	if (name == NULL) return NULL;
	if (name[0] != '~') return strdup(name);
	const char *home = getenv("HOME");
	if (home == NULL) return NULL;
	size_t home_length = strlen(home);
	size_t name_length = strlen(name);
	if (name_length > SIZE_MAX - 2 ||
			home_length > SIZE_MAX - name_length - 2) return NULL;
	size_t length = home_length + name_length + 2;
	char *expanded = malloc(length);
	if (expanded != NULL)
		(void)snprintf(expanded, length, "%s/%s", home, name + 1);
	return expanded;
}

static bool file_to_cut_buffer(struct server *server, const char *name) {
	char *expanded = expand_filename(name);
	if (expanded == NULL) return false;
	int descriptor = open(expanded, O_RDONLY);
	if (descriptor < 0) {
		wlr_log_errno(WLR_ERROR, "unable to open cut-buffer file %s", expanded);
		free(expanded);
		return false;
	}
	char bytes[4095];
	ssize_t count = read(descriptor, bytes, sizeof(bytes));
	int read_error = count < 0 ? errno : 0;
	if (close(descriptor) < 0)
		wlr_log_errno(WLR_DEBUG, "%s", "failed to close cut-buffer file");
	free(expanded);
	if (count < 0) {
		wlr_log(WLR_ERROR, "unable to read cut-buffer file: %s",
			strerror(read_error));
		return false;
	}
	return count > 0 && replace_cut_buffer(server, bytes, (size_t)count);
}

static void cut_text(struct server *server, const char *text) {
	if (text == NULL) text = "";
	size_t length = strlen(text);
	if (length == SIZE_MAX) return;
	char *line = malloc(length + 1);
	if (line == NULL) return;
	memcpy(line, text, length);
	line[length] = '\n';
	(void)replace_cut_buffer(server, line, length + 1);
	free(line);
}

static void cut_file_from_buffer(struct server *server) {
	const char *bytes = server->cut_buffer_bytes;
	size_t length = server->cut_buffer_length;
	bool truncated = false;
	char *fetched = NULL;
	xcb_connection_t *connection = NULL;
	xcb_window_t root = XCB_WINDOW_NONE;
	if (xwayland_root(server, &connection, &root)) {
		fetched = fetch_cut_buffer(server, &length, &truncated);
		if (fetched == NULL) return;
		bytes = fetched;
	}
	char *filename = cut_buffer_filename(bytes, length, truncated);
	if (filename != NULL) {
		(void)file_to_cut_buffer(server, filename);
		free(filename);
	}
	free(fetched);
}

static void finish_cut_buffer(struct server *server) {
	if (server->cut_buffer_source != NULL)
		wlr_data_source_destroy(&server->cut_buffer_source->source);
	free(server->cut_buffer_bytes);
	server->cut_buffer_bytes = NULL;
	server->cut_buffer_length = 0;
}

static void refresh_output_configuration(struct server *server) {
	float background[4];
	configured_color(server, "DefaultBackground", "white", NULL, background);
	struct output *output;
	wl_list_for_each(output, &server->outputs, link) {
		if (output->background == NULL) continue;
		struct wlr_box box = {0};
		if (output->in_layout)
			wlr_output_layout_get_box(server->output_layout, output->wlr, &box);
		bool active = output->wlr->enabled && output->in_layout &&
			box.width > 0 && box.height > 0;
		wlr_scene_node_set_enabled(&output->background->node, active);
		if (!active) continue;
		wlr_scene_rect_set_color(output->background, background);
		wlr_scene_rect_set_size(output->background, box.width, box.height);
		wlr_scene_node_set_position(&output->background->node, box.x, box.y);
	}
}

static bool output_is_enabled_managed(struct server *server,
		const struct output *target) {
	if (target == NULL) return false;
	struct output *output;
	wl_list_for_each(output, &server->outputs, link) {
		if (output == target)
			return output->wlr->enabled && output->in_layout;
	}
	return false;
}

static size_t enabled_output_count(struct server *server) {
	size_t count = 0;
	struct output *output;
	wl_list_for_each(output, &server->outputs, link)
		if (output->wlr->enabled && output->in_layout) ++count;
	return count;
}

static bool output_current_area(struct server *server,
		const struct output *target, struct wtwm_placement_area *area) {
	if (target == NULL) return false;
	struct output *output;
	wl_list_for_each(output, &server->outputs, link) {
		if (output != target) continue;
		if (!output->wlr->enabled || !output->in_layout) return false;
		struct wlr_box box = {0};
		wlr_output_layout_get_box(server->output_layout, output->wlr, &box);
		if (box.width <= 0 || box.height <= 0) return false;
		if (area != NULL) {
			*area = (struct wtwm_placement_area){
				.x = box.x,
				.y = box.y,
				.width = box.width,
				.height = box.height,
			};
		}
		return true;
	}
	return false;
}

static bool placement_area_equal(const struct wtwm_placement_area *left,
		const struct wtwm_placement_area *right) {
	return left->x == right->x && left->y == right->y &&
		left->width == right->width && left->height == right->height;
}

static void mark_toplevel_restoration_pending(struct toplevel *toplevel) {
	if (!toplevel->restoration_pending) {
		toplevel->restoration_frame_visible = toplevel->tree != NULL &&
			toplevel->tree->node.enabled;
		toplevel->restoration_icon_visible = toplevel->icon_tree != NULL &&
			toplevel->icon_tree->node.enabled;
	}
	toplevel->restoration_pending = true;
	if (toplevel->tree != NULL)
		wlr_scene_node_set_enabled(&toplevel->tree->node, false);
	if (toplevel->icon_tree != NULL)
		wlr_scene_node_set_enabled(&toplevel->icon_tree->node, false);
}

static void restore_toplevel_scene_visibility(struct toplevel *toplevel) {
	if (!toplevel->restoration_pending) return;
	if (toplevel->tree != NULL)
		wlr_scene_node_set_enabled(&toplevel->tree->node,
			toplevel->restoration_frame_visible);
	if (toplevel->icon_tree != NULL)
		wlr_scene_node_set_enabled(&toplevel->icon_tree->node,
			toplevel->restoration_icon_visible);
	toplevel->restoration_pending = false;
	toplevel->restoration_frame_visible = false;
	toplevel->restoration_icon_visible = false;
}

static bool restoration_icon_uses_planned_position(
		const struct toplevel *toplevel) {
	return !toplevel->icon_region_allocated;
}

static bool apply_restored_zoom(struct toplevel *toplevel,
		const struct wtwm_output_restore_record *record,
		const struct restoration_output_snapshot *after,
		struct wtwm_interaction_box *applied) {
	if (record->target_output < 0 ||
			(size_t)record->target_output >= after->count) return false;
	enum wtwm_action_type mode = toplevel->zoom.mode;
	struct wtwm_interaction_box saved = toplevel->zoom.saved;
	struct wtwm_frame_geometry geometry;
	toplevel_geometry(toplevel, &geometry);
	struct wtwm_restore_box target =
		after->outputs[record->target_output].box;
	struct wtwm_interaction_box output = {
		.x = target.x,
		.y = target.y,
		.width = target.width,
		.height = target.height,
	};
	struct wtwm_interaction_box current = {
		.x = record->frame.x,
		.y = record->frame.y,
		.width = toplevel->width,
		.height = toplevel->height,
	};
	struct wtwm_zoom_state temporary = {0};
	struct wtwm_interaction_box next = wtwm_action_zoom(mode, &output,
		geometry.outer_width - toplevel->width,
		geometry.outer_height - toplevel->height, &current, &temporary);
	constrain_toplevel_size(toplevel, &next.width, &next.height);
	set_toplevel_box(toplevel, next.x, next.y, next.width, next.height);
	toplevel->zoom.mode = mode;
	toplevel->zoom.saved = saved;
	if (applied != NULL) *applied = next;
	return true;
}

static void preserve_pending_source(struct server *server,
		struct restoration_transaction *transaction) {
	if (server->restoration_pending_source.count != 0) return;
	restoration_output_snapshot_finish(&server->restoration_pending_source);
	server->restoration_pending_source = transaction->before;
	transaction->before = (struct restoration_output_snapshot){0};
}

static void restoration_emergency_hide(struct server *server) {
	preserve_pending_source(server, &server->restoration);
	if (server->restoration.client_count != 0) {
		for (size_t index = 0;
				index < server->restoration.client_count; ++index)
			mark_toplevel_restoration_pending(
				server->restoration.toplevels[index]);
		return;
	}
	struct toplevel *toplevel;
	wl_list_for_each(toplevel, &server->toplevels, link)
		if (restoration_client_eligible(toplevel, false))
			mark_toplevel_restoration_pending(toplevel);
}

static bool apply_output_restoration(struct server *server) {
	struct restoration_transaction *transaction = &server->restoration;
	if (!transaction->prepared && !prepare_restoration_transaction(server)) {
		restoration_emergency_hide(server);
		return false;
	}
	struct restoration_output_snapshot after = {0};
	if (!restoration_output_snapshot_capture(server, &after)) {
		restoration_emergency_hide(server);
		return false;
	}
	struct wtwm_output_restore_snapshot before_snapshot = {
		.outputs = transaction->before.outputs,
		.count = transaction->before.count,
	};
	struct wtwm_output_restore_snapshot after_snapshot = {
		.outputs = after.outputs,
		.count = after.count,
	};
	struct wtwm_output_restore_plan plan;
	wtwm_output_restore_plan_init(&plan);
	if (!wtwm_output_restore_plan_build(&before_snapshot, &after_snapshot,
			transaction->clients, transaction->client_count, &plan)) {
		restoration_output_snapshot_finish(&after);
		restoration_emergency_hide(server);
		return false;
	}
	if (after.count == 0)
		preserve_pending_source(server, transaction);

	for (size_t index = 0; index < plan.count; ++index) {
		struct toplevel *toplevel = transaction->toplevels[index];
		const struct wtwm_output_restore_record *record =
			&plan.records[index];
		if (record->pending) {
			mark_toplevel_restoration_pending(toplevel);
			continue;
		}
		bool was_pending = toplevel->restoration_pending;
		if (record->zoom_restore_changed) {
			toplevel->zoom.saved.x = record->zoom_restore.x;
			toplevel->zoom.saved.y = record->zoom_restore.y;
		}
		struct wtwm_interaction_box applied_zoom = {0};
		bool zoom_applied = record->recompute_zoom &&
			apply_restored_zoom(toplevel, record, &after, &applied_zoom);
		if (!record->recompute_zoom && record->frame_changed)
			set_toplevel_position(toplevel, record->frame.x, record->frame.y);
		if (record->icon_changed &&
				restoration_icon_uses_planned_position(toplevel)) {
			toplevel->icon_x = record->icon.x;
			toplevel->icon_y = record->icon.y;
			if (toplevel->icon_tree != NULL)
				wlr_scene_node_set_position(&toplevel->icon_tree->node,
					toplevel->icon_x, toplevel->icon_y);
		}
		if (was_pending) restore_toplevel_scene_visibility(toplevel);
		if (record->frame_changed || record->icon_changed ||
				record->zoom_restore_changed || zoom_applied || was_pending) {
			if (zoom_applied)
				test_trace_toplevel_event_at(toplevel, "restore", "topology",
					applied_zoom.x, applied_zoom.y,
					applied_zoom.width, applied_zoom.height);
			else
				test_trace_toplevel_event(toplevel, "restore", "topology");
		}
	}

	if (after.count > 0)
		restoration_output_snapshot_finish(
			&server->restoration_pending_source);
	wtwm_output_restore_plan_finish(&plan);
	restoration_output_snapshot_finish(&after);
	return true;
}

static void repair_topology_operations(struct server *server) {
	if (server->menu.tree != NULL) {
		struct wtwm_placement_area current;
		if (!output_current_area(server, server->menu.output, &current) ||
				!placement_area_equal(&current, &server->menu.output_area)) {
			hide_menu(server);
			memset(&server->continuation, 0, sizeof(server->continuation));
		}
	}
	server->deferred_root_action_active = false;

	if (server->grabbed == NULL) return;
	struct wtwm_placement_area current;
	if (output_current_area(server, server->interaction.output, &current) &&
			placement_area_equal(&current, &server->interaction.output_area))
		return;
	if (server->interaction.intent == INTERACTION_INITIAL_POSITION ||
			server->interaction.intent == INTERACTION_INITIAL_CONFIRM ||
			server->interaction.intent == INTERACTION_INITIAL_RESIZE) {
		struct toplevel *pending = server->grabbed;
		reset_cursor(server);
		pending->placement_waiting_output = true;
		pending->placement_output = NULL;
		return;
	}
	finish_interactive(server, true);
}

static void refresh_output_topology(struct server *server) {
	if (server->shutting_down) return;
	if (server->topology_epoch != UINT64_MAX) ++server->topology_epoch;
	if (!output_is_enabled_managed(server,
			server->screen_warp_previous_output)) {
		server->screen_warp_previous_output = NULL;
		server->screen_warp.previous = -1;
	}
	repair_topology_operations(server);
	refresh_output_configuration(server);
	rebuild_icon_layout(server);
	refresh_icon_managers(server);
	bool restoration_ok = apply_output_restoration(server);

	if (enabled_output_count(server) == 0) {
		server->pointer_toplevel = NULL;
		server->pointer_context = 0;
		if (server->seat != NULL) wlr_seat_pointer_clear_focus(server->seat);
		return;
	}
	if (server->cursor != NULL) {
		struct wtwm_output_order *snapshot = NULL;
		struct wtwm_placement_area *areas = NULL;
		size_t count = 0;
		double cursor_x = server->cursor->x;
		double cursor_y = server->cursor->y;
		bool inside = false;
		if (output_area_snapshot(server, &snapshot, &areas, &count)) {
			for (size_t index = 0; index < count; ++index) {
				int64_t right = (int64_t)areas[index].x + areas[index].width;
				int64_t bottom = (int64_t)areas[index].y + areas[index].height;
				if (cursor_x >= areas[index].x && cursor_x < (double)right &&
						cursor_y >= areas[index].y && cursor_y < (double)bottom) {
					inside = true;
					break;
				}
			}
			if (!inside) {
				int point_x = cursor_x <= INT_MIN ? INT_MIN :
					(cursor_x >= INT_MAX ? INT_MAX : (int)cursor_x);
				int point_y = cursor_y <= INT_MIN ? INT_MIN :
					(cursor_y >= INT_MAX ? INT_MAX : (int)cursor_y);
				int nearest_x = 0, nearest_y = 0;
				if (wtwm_placement_nearest_point(areas, count, point_x, point_y,
						&nearest_x, &nearest_y))
					wlr_cursor_warp_closest(server->cursor, NULL,
						nearest_x, nearest_y);
			}
		}
		free(areas);
		wtwm_output_order_destroy(snapshot);
		if (server->seat != NULL) refresh_pointer_after_restart(server);
	}
	if (restoration_ok) resume_output_waiting_toplevels(server);
	schedule_refresh(server);
}

static bool begin_output_topology_mutation(struct server *server) {
	bool prepared = server->topology_mutation_depth != 0 ||
		prepare_restoration_transaction(server);
	++server->topology_mutation_depth;
	return prepared;
}

static void finish_output_topology_mutation(struct server *server,
		bool changed) {
	if (server->topology_mutation_depth == 0) return;
	server->topology_refresh_pending |= changed;
	--server->topology_mutation_depth;
	if (server->topology_mutation_depth == 0) {
		if (server->topology_refresh_pending) {
			server->topology_refresh_pending = false;
			refresh_output_topology(server);
		}
		restoration_transaction_finish(&server->restoration);
	}
}

static void output_layout_change(struct wl_listener *listener, void *data) {
	(void)data;
	struct server *server = wl_container_of(listener, server,
		output_layout_change);
	if (server->topology_mutation_depth != 0) {
		server->topology_refresh_pending = true;
		return;
	}
	if (!prepare_restoration_transaction(server)) {
		wlr_log(WLR_ERROR, "%s",
			"unable to prepare output-layout restoration");
		return;
	}
	refresh_output_topology(server);
	restoration_transaction_finish(&server->restoration);
}

static bool rebuild_toplevel_title(struct toplevel *toplevel) {
	if (toplevel->title_tree != NULL)
		wlr_scene_node_destroy(&toplevel->title_tree->node);
	free(toplevel->title_buttons);
	toplevel->title_tree = NULL;
	toplevel->title = NULL;
	toplevel->focus_mark = NULL;
	toplevel->title_buttons = NULL;
	toplevel->title_button_count = 0;
	toplevel->title_text = NULL;
	toplevel->title_text_height = 0;
	toplevel->title_text_width = 0;
	toplevel->title_font_ascent = 0;
	return create_title_scene(toplevel);
}

static void refresh_toplevel_configuration(struct toplevel *toplevel) {
	int frame_x = toplevel->tree != NULL ? toplevel->tree->node.x :
		toplevel->frame_x;
	int frame_y = toplevel->tree != NULL ? toplevel->tree->node.y :
		toplevel->frame_y;
	toplevel->border_width = configured_border_width(toplevel->server);
	toplevel->title_bar_height = configured_title_bar_height(toplevel->server);
	toplevel->auto_raise = toplevel->server->config.auto_raise ||
		toplevel_matches(&toplevel->server->config.auto_raise_windows, toplevel);
	toplevel->iconify_by_unmapping = should_iconify_by_unmapping(toplevel);
	if (!rebuild_toplevel_title(toplevel)) {
		wlr_log(WLR_ERROR, "unable to rebuild decorations for '%s'",
			toplevel_title(toplevel));
		return;
	}
	update_title_text(toplevel);
	bool decorated = should_decorate(toplevel);
	set_decorated(toplevel, decorated);
	if (toplevel->xwayland != NULL && toplevel->mapped &&
			!toplevel->xwayland->override_redirect)
		configure_xwayland_frame(toplevel, frame_x, frame_y,
			toplevel->width, toplevel->height);
	else
		update_decoration(toplevel);
	clear_icon_manager_render_cache(toplevel);
	destroy_icon_scene(toplevel);
}

static bool restart_compositor_state(struct server *server,
		const char *config_path) {
	struct wtwm_config replacement;
	wtwm_config_init(&replacement);
	char error[1024];
	if (!wtwm_config_load_for_screen(&replacement, config_path, 0, error,
			sizeof(error))) {
		wlr_log(WLR_ERROR, "restart configuration rejected: %s", error);
		wtwm_config_finish(&replacement);
		(void)ring_bell(server);
		return false;
	}

	/* Config-owned menus and function continuations must not survive the
	 * atomic swap.  The Wayland display, backend, Xwayland server, client
	 * resources, mapping, stacking, focus, and selections remain live. */
	hide_menu(server);
	memset(&server->continuation, 0, sizeof(server->continuation));
	server->deferred_root_action_active = false;
	reset_cursor(server);
	finish_icon_animation(server);

	struct wtwm_config previous = server->config;
	server->config = replacement;
	memset(&replacement, 0, sizeof(replacement));
	wtwm_config_finish(&previous);
	if (server->config.warning_count)
		wlr_log(WLR_INFO,
			"%zu twm directives accepted but not effective; run wtwm-config for details",
			server->config.warning_count);

	wtwm_action_screen_warp_init(&server->screen_warp);
	server->screen_warp_previous_output = NULL;
	server->ring_leader = NULL;
	server->icon_manager_down_identity = 0;
	wtwm_random_placement_init(&server->random_placement);
	refresh_output_configuration(server);

	struct toplevel *toplevel;
	wl_list_for_each(toplevel, &server->toplevels, link) {
		refresh_toplevel_configuration(toplevel);
		toplevel->icon_manager_identity = 0;
	}
	rebuild_icon_layout(server);
	initialize_icon_managers(server);
	wl_list_for_each(toplevel, &server->toplevels, link) {
		reserve_icon_manager_toplevel(toplevel);
		refresh_toplevel_icon(toplevel);
	}
	refresh_icon_managers(server);
	server->cursor_role[0] = '\0';
	refresh_pointer_after_restart(server);
	schedule_refresh(server);
	wlr_log(WLR_INFO, "%s",
		"restarted compositor configuration in place; clients preserved");
	return true;
}

static void restart_compositor_idle(void *data) {
	struct server *server = data;
	server->restart_idle = NULL;
	char *config_path = server->restart_config_path;
	bool adopt_config_path = server->restart_adopt_config_path;
	server->restart_config_path = NULL;
	server->restart_adopt_config_path = false;
	bool restarted = restart_compositor_state(server,
		config_path != NULL ? config_path : server->config_path);
	if (restarted && adopt_config_path) {
		free(server->adopted_config_path);
		server->adopted_config_path = config_path;
		server->config_path = config_path;
		config_path = NULL;
		wlr_log(WLR_INFO, "completed safe f.startwm handoff to %s -f %s",
			server->program_name, server->config_path);
	}
	free(config_path);
}

static bool request_compositor_reload(struct server *server,
		const char *config_path, bool adopt_config_path) {
	if (server->restart_idle != NULL) {
		wlr_log(WLR_ERROR, "%s", "compositor reload is already pending");
		return false;
	}
	if (config_path != NULL) {
		server->restart_config_path = strdup(config_path);
		if (server->restart_config_path == NULL) {
			wlr_log(WLR_ERROR, "%s",
				"unable to copy compositor handoff configuration path");
			return false;
		}
	}
	server->restart_adopt_config_path = adopt_config_path;
	server->restart_idle = wl_event_loop_add_idle(
		wl_display_get_event_loop(server->display), restart_compositor_idle,
		server);
	if (server->restart_idle == NULL) {
		wlr_log(WLR_ERROR, "%s", "unable to schedule compositor restart");
		free(server->restart_config_path);
		server->restart_config_path = NULL;
		server->restart_adopt_config_path = false;
		return false;
	}
	return true;
}

static void request_compositor_restart(struct server *server) {
	(void)request_compositor_reload(server, NULL, false);
}

static bool request_startwm_handoff(struct server *server,
		const char *command) {
	struct wtwm_command_plan plan;
	enum wtwm_command_result result = wtwm_command_plan_create(command, &plan);
	if (result != WTWM_COMMAND_OK) {
		wlr_log(WLR_ERROR, "f.startwm handoff rejected: %s",
			wtwm_command_result_message(result));
		return false;
	}
	const char *config_path = NULL;
	enum wtwm_handoff_result handoff = wtwm_command_handoff(&plan,
		server->program_name, &config_path);
	bool requested = false;
	if (handoff == WTWM_HANDOFF_RELOAD) {
		requested = request_compositor_reload(server, NULL, false);
	} else if (handoff == WTWM_HANDOFF_RELOAD_CONFIG) {
		requested = request_compositor_reload(server, config_path, true);
	} else {
		wlr_log(WLR_ERROR,
			"f.startwm handoff unsupported without transferable Wayland client state: %s",
			command != NULL ? command : "");
	}
	wtwm_command_plan_destroy(&plan);
	return requested;
}

static void finish_compositor_reload(struct server *server) {
	if (server->restart_idle != NULL)
		wl_event_source_remove(server->restart_idle);
	server->restart_idle = NULL;
	free(server->restart_config_path);
	server->restart_config_path = NULL;
	free(server->adopted_config_path);
	server->adopted_config_path = NULL;
}

static void execute_action(struct server *server, struct toplevel *toplevel,
		const struct wtwm_action *action, uint32_t context) {
	/* Reference twm refuses f.resize from a key binding and on an icon before
	 * it enters the select-a-window path. */
	if (action->type == WTWM_ACTION_RESIZE &&
			(server->action_from_key || context == WTWM_CONTEXT_ICON)) return;
	if (toplevel == NULL && context == WTWM_CONTEXT_ROOT &&
			action_needs_toplevel(action->type)) {
		server->deferred_root_action = *action;
		server->deferred_root_action_active = true;
		return;
	}
	switch (action->type) {
	case WTWM_ACTION_NOP:
	case WTWM_ACTION_TITLE:
	case WTWM_ACTION_DELTASTOP:
		break;
	case WTWM_ACTION_BEEP:
		if (!ring_bell(server))
			wlr_log(WLR_DEBUG, "%s", "f.beep has no native Wayland bell protocol");
		break;
	case WTWM_ACTION_MOVE: case WTWM_ACTION_FORCEMOVE:
		begin_interactive(toplevel, CURSOR_MOVE, 0,
			action->type == WTWM_ACTION_FORCEMOVE,
			context == WTWM_CONTEXT_TITLE, server->current_input_time_ms); break;
	case WTWM_ACTION_RESIZE:
		begin_interactive(toplevel, CURSOR_RESIZE, 0, false,
			context == WTWM_CONTEXT_TITLE, server->current_input_time_ms); break;
	case WTWM_ACTION_RAISE:
		raise_toplevel(toplevel);
		break;
	case WTWM_ACTION_LOWER:
		lower_toplevel(toplevel); break;
	case WTWM_ACTION_RAISELOWER:
		if (!server->last_interaction_moved) raise_lower_toplevel(toplevel);
		break;
	case WTWM_ACTION_CIRCLEUP:
		circulate_toplevels(server, true);
		break;
	case WTWM_ACTION_CIRCLEDOWN:
		circulate_toplevels(server, false);
		break;
	case WTWM_ACTION_ICONIFY:
		if (toplevel != NULL && toplevel->iconified) {
			set_toplevel_iconified(toplevel, false);
			if (!server->config.no_raise_on_deiconify)
				raise_toplevel_group(toplevel);
		} else {
			set_toplevel_iconified_at(toplevel, true,
				(int)server->cursor->x - 5, (int)server->cursor->y - 5);
		}
		break;
	case WTWM_ACTION_DEICONIFY:
		if (toplevel) {
			set_toplevel_iconified(toplevel, false);
			if (!server->config.no_raise_on_deiconify)
				raise_toplevel_group(toplevel);
		}
		break;
	case WTWM_ACTION_FOCUS:
		toggle_click_focus(server, toplevel);
		break;
	case WTWM_ACTION_UNFOCUS:
		server->focus_root = true;
		clear_keyboard_focus(server); break;
	case WTWM_ACTION_DELETE:
		if (toplevel) delete_toplevel(toplevel);
		break;
	case WTWM_ACTION_DESTROY:
		if (toplevel) destroy_toplevel_client(toplevel);
		break;
	case WTWM_ACTION_EXEC:
		spawn_command(action->argument); break;
	case WTWM_ACTION_MENU:
		/* Pointer routes intercept F_MENU before ExecuteFunction. */
		break;
	case WTWM_ACTION_FUNCTION: start_action_function(server, toplevel,
		find_function(server, action->argument), context); break;
	case WTWM_ACTION_REFRESH:
	case WTWM_ACTION_WINREFRESH:
		schedule_refresh(server); break;
	case WTWM_ACTION_ZOOM:
	case WTWM_ACTION_HORIZOOM:
	case WTWM_ACTION_FULLZOOM:
	case WTWM_ACTION_LEFTZOOM:
	case WTWM_ACTION_RIGHTZOOM:
	case WTWM_ACTION_TOPZOOM:
	case WTWM_ACTION_BOTTOMZOOM:
		apply_zoom(toplevel, action->type); break;
	case WTWM_ACTION_WARPNEXT:
		warp_cycle(server, true, false); break;
	case WTWM_ACTION_WARPPREV:
		warp_cycle(server, false, false); break;
	case WTWM_ACTION_WARPTO:
		warp_to_name(server, action->argument); break;
	case WTWM_ACTION_WARPRING:
		warp_cycle(server, strcmp(action->argument, "next") == 0, true); break;
	case WTWM_ACTION_WARPTOSCREEN:
		warp_to_screen(server, action->argument); break;
	case WTWM_ACTION_WARPTOICONMGR:
		warp_to_icon_manager(server, toplevel, action->argument); break;
	case WTWM_ACTION_AUTORAISE:
		if (toplevel != NULL) toplevel->auto_raise = !toplevel->auto_raise;
		break;
	case WTWM_ACTION_ICONMGR_UP:
	case WTWM_ACTION_ICONMGR_DOWN:
	case WTWM_ACTION_ICONMGR_LEFT:
	case WTWM_ACTION_ICONMGR_RIGHT:
	case WTWM_ACTION_ICONMGR_FORWARD:
	case WTWM_ACTION_ICONMGR_BACKWARD:
	case WTWM_ACTION_ICONMGR_NEXT:
	case WTWM_ACTION_ICONMGR_PREVIOUS:
		move_icon_manager_selection(server, action->type); break;
	case WTWM_ACTION_ICONMGR_SHOW:
		(void)wtwm_icon_manager_set_visible(&server->icon_managers,
			action_icon_manager_identity(server, toplevel), true);
		refresh_icon_managers(server); break;
	case WTWM_ACTION_ICONMGR_HIDE:
		(void)wtwm_icon_manager_set_visible(&server->icon_managers,
			action_icon_manager_identity(server, toplevel), false);
		refresh_icon_managers(server); break;
	case WTWM_ACTION_ICONMGR_SORT:
		(void)wtwm_icon_manager_sort(&server->icon_managers,
			action_icon_manager_identity(server, toplevel));
		refresh_icon_managers(server); break;
	case WTWM_ACTION_IDENTIFY:
		wlr_log(WLR_INFO, "window: title='%s' type=%s",
			toplevel_title(toplevel), toplevel->xwayland != NULL ? "X11" : "Wayland");
		break;
	case WTWM_ACTION_VERSION:
		wlr_log(WLR_INFO, "%s", "wtwm 0.1.0 (twm 1.0.13.1 compatibility)");
		break;
	case WTWM_ACTION_PRIORITY:
		wlr_log(WLR_DEBUG, "%s",
			"f.priority is inactive without the X Sync priority extension");
		break;
	case WTWM_ACTION_STARTWM:
		if (!request_startwm_handoff(server, action->argument))
			(void)ring_bell(server);
		break;
	case WTWM_ACTION_SAVEYOURSELF:
		{
			bool notified = send_save_yourself(toplevel);
			bool saved = save_compositor_session(server);
			if (toplevel != NULL && toplevel->xwayland != NULL && !notified) {
				wlr_log(WLR_DEBUG, "%s",
					"f.saveyourself persisted compositor state but the X11 client has no WM_SAVE_YOURSELF protocol");
				(void)ring_bell(server);
			} else if (!notified && !saved) {
				wlr_log(WLR_ERROR, "%s",
					"f.saveyourself could neither persist compositor state nor notify the client");
				(void)ring_bell(server);
			} else if (!notified) {
				wlr_log(WLR_DEBUG, "%s",
					"f.saveyourself persisted compositor state; client has no WM_SAVE_YOURSELF protocol");
			}
		}
		break;
	case WTWM_ACTION_CUT:
		cut_text(server, action->argument); break;
	case WTWM_ACTION_CUTFILE:
		cut_file_from_buffer(server); break;
	case WTWM_ACTION_FILE:
		(void)file_to_cut_buffer(server, action->argument); break;
	case WTWM_ACTION_COLORMAP:
		apply_colormap_action(server, toplevel, action->argument);
		break;
	case WTWM_ACTION_RESTART:
		request_compositor_restart(server);
		break;
	case WTWM_ACTION_QUIT: wl_display_terminate(server->display); break;
	case WTWM_ACTION_UNSUPPORTED:
		wlr_log(WLR_ERROR, "unsupported action escaped parser: %s", action->name);
		break;
	}
}

static void execute_pointer_action(struct server *server,
		struct toplevel *toplevel, const struct wtwm_action *action,
		uint32_t context) {
	if (action->type == WTWM_ACTION_MENU)
		show_menu(server, action->argument, toplevel);
	else
		execute_action(server, toplevel, action, context);
}

static uint32_t current_modifiers(struct server *server) {
	struct wlr_keyboard *keyboard = wlr_seat_get_keyboard(server->seat);
	if (keyboard == NULL) return 0;
	uint32_t wlr = wlr_keyboard_get_modifiers(keyboard);
	uint32_t mods = 0;
	if (wlr & WLR_MODIFIER_SHIFT) mods |= WTWM_MOD_SHIFT;
	if (wlr & WLR_MODIFIER_CAPS) mods |= WTWM_MOD_LOCK;
	if (wlr & WLR_MODIFIER_CTRL) mods |= WTWM_MOD_CONTROL;
	if (wlr & WLR_MODIFIER_ALT) mods |= WTWM_MOD_META1;
	if (wlr & WLR_MODIFIER_LOGO) mods |= WTWM_MOD_META4;
	static const struct {
		const char *name;
		uint32_t modifier;
	} xkb_modifiers[] = {
		{"Mod1", WTWM_MOD_META1},
		{"Mod2", WTWM_MOD_META2},
		{"Mod3", WTWM_MOD_META3},
		{"Mod4", WTWM_MOD_META4},
		{"Mod5", WTWM_MOD_META5},
	};
	for (size_t i = 0; i < sizeof(xkb_modifiers) / sizeof(xkb_modifiers[0]); ++i) {
		if (xkb_state_mod_name_is_active(keyboard->xkb_state,
				xkb_modifiers[i].name, XKB_STATE_MODS_EFFECTIVE) > 0)
			mods |= xkb_modifiers[i].modifier;
	}
	return mods;
}

static const char *binding_context_name(uint32_t context) {
	switch (context) {
	case WTWM_CONTEXT_ROOT: return "root";
	case WTWM_CONTEXT_WINDOW: return "window";
	case WTWM_CONTEXT_TITLE: return "title";
	case WTWM_CONTEXT_ICON: return "icon";
	case WTWM_CONTEXT_FRAME: return "frame";
	case WTWM_CONTEXT_ICONMGR: return "iconmgr";
	default: return "none";
	}
}

static bool dispatch_binding(struct server *server, enum wtwm_binding_type type,
	unsigned button, const char *key, uint32_t context, struct toplevel *toplevel) {
	uint32_t modifiers = current_modifiers(server);
	uint32_t used = wtwm_bindings_used_modifiers(server->config.bindings,
		server->config.binding_count);
	if (type == WTWM_BINDING_KEY) {
		/* C_NAME is one independent key/modifier slot.  Its selector is applied
		 * to every managed client, by title then resource/app-id then class. */
		const struct wtwm_binding *named = NULL;
		for (size_t i = server->config.binding_count; i > 0; --i) {
			const struct wtwm_binding *candidate = &server->config.bindings[i - 1];
			if (candidate->type == type && candidate->window_name[0] != '\0' &&
					key != NULL && strcmp(candidate->key, key) == 0 &&
					candidate->modifiers == (modifiers & used)) {
				named = candidate;
				break;
			}
		}
		if (named != NULL) {
			size_t selector_length = strlen(named->window_name);
			size_t client_count = 0;
			struct toplevel *item;
			wl_list_for_each(item, &server->toplevels, link) ++client_count;
			struct toplevel **clients = client_count == 0 ? NULL :
				calloc(client_count, sizeof(*clients));
			if (client_count != 0 && clients == NULL) return false;
			size_t client_index = 0;
			wl_list_for_each(item, &server->toplevels, link)
				clients[client_index++] = item;
			for (unsigned category = 0; category < 3; ++category) {
				bool matched = false;
				for (client_index = 0; client_index < client_count; ++client_index) {
					item = clients[client_index];
					if (!item->mapped || item->placement_pending) continue;
					struct wtwm_client_identity identity = toplevel_identity(item);
					const char *value = category == 0 ?
						(identity.name != NULL ? identity.name : identity.title) :
						(category == 1 ? (identity.resource_name != NULL ?
						identity.resource_name : identity.app_id) : identity.resource_class);
					if (value == NULL || strncmp(value, named->window_name,
							selector_length) != 0) continue;
					test_trace_toplevel_event(item, "binding", "frame");
					bool previous_from_key = server->action_from_key;
					server->action_from_key = true;
					execute_action(server, item, &named->action, WTWM_CONTEXT_FRAME);
					server->action_from_key = previous_from_key;
					matched = true;
				}
				if (matched) {
					free(clients);
					return true;
				}
			}
			free(clients);
		}
	}
	struct wtwm_binding_trigger trigger = {
		.type = type,
		.button = button,
		.key = key,
		.modifiers = modifiers,
		.context = context,
		.client = NULL,
	};
	const struct wtwm_binding *binding = wtwm_bindings_select(
		server->config.bindings, server->config.binding_count, &trigger);
	if (binding == NULL) return false;
	if (toplevel != NULL)
		test_trace_toplevel_event(toplevel, "binding",
			binding_context_name(context));
	bool previous_from_key = server->action_from_key;
	server->action_from_key = type == WTWM_BINDING_KEY;
	if (type == WTWM_BINDING_BUTTON)
		execute_pointer_action(server, toplevel, &binding->action, context);
	else
		execute_action(server, toplevel, &binding->action, context);
	server->action_from_key = previous_from_key;
	return true;
}

static bool scene_node_descends_from(struct wlr_scene_node *node,
		struct wlr_scene_tree *ancestor) {
	while (node != NULL) {
		if (node == &ancestor->node) return true;
		struct wlr_scene_tree *parent = node->parent;
		node = parent != NULL ? &parent->node : NULL;
	}
	return false;
}

static struct hit_result desktop_at(struct server *server, double lx, double ly) {
	struct hit_result hit = {0};
	double sx = 0, sy = 0;
	struct wlr_scene_node *node = wlr_scene_node_at(&server->scene->tree.node,
		lx, ly, &sx, &sy);
	if (node == NULL) return hit;
	struct wlr_scene_node *leaf = node;
	struct wlr_scene_tree *tree = node->parent;
	struct output *output;
	wl_list_for_each(output, &server->outputs, link) {
		if (output->wlr->enabled && output->background != NULL &&
				leaf == &output->background->node) {
			hit.context = WTWM_CONTEXT_ROOT;
			return hit;
		}
	}
	for (size_t i = 0; i < server->icon_manager_view_count; ++i) {
		struct icon_manager_view *view = &server->icon_manager_views[i];
		if (view->tree == NULL ||
				!scene_node_descends_from(leaf, view->tree)) continue;
		hit.toplevel = toplevel_from_scene_tree(tree);
		hit.context = WTWM_CONTEXT_ICONMGR;
		return hit;
	}
	hit.toplevel = toplevel_from_scene_tree(tree);
	if (hit.toplevel == NULL) return hit;
	hit.context = WTWM_CONTEXT_FRAME;
	if (hit.toplevel->icon_tree != NULL &&
			(tree == hit.toplevel->icon_tree ||
			leaf == &hit.toplevel->icon_background->node)) {
		hit.context = WTWM_CONTEXT_ICON;
		return hit;
	}
	if (leaf->type == WLR_SCENE_NODE_BUFFER) {
		struct wlr_scene_surface *scene_surface = wlr_scene_surface_try_from_buffer(
			wlr_scene_buffer_from_node(leaf));
		if (scene_surface != NULL) {
			hit.surface = scene_surface->surface;
			hit.sx = sx;
			hit.sy = sy;
			hit.context = WTWM_CONTEXT_WINDOW;
		}
	}
	if (hit.toplevel->title && (tree == hit.toplevel->title_tree ||
		leaf == &hit.toplevel->title->node ||
		leaf == &hit.toplevel->focus_mark->node ||
		leaf == &hit.toplevel->title_text->node)) {
		hit.context = WTWM_CONTEXT_TITLE;
		for (size_t i = 0; i < hit.toplevel->title_button_count; ++i) {
			struct title_button_view *button = &hit.toplevel->title_buttons[i];
			if (leaf == &button->border->node ||
					leaf == &button->background->node ||
					leaf == &button->bitmap_node->node) {
				hit.on_title_button = true;
				hit.title_button_index = i;
				break;
			}
		}
	}
	if (hit.toplevel->xwayland != NULL &&
			hit.toplevel->xwayland->override_redirect) hit.toplevel = NULL;
	return hit;
}

static bool toplevel_supports_take_focus(const struct toplevel *toplevel) {
	return xwayland_supports_protocol(toplevel,
		toplevel->server->atom_wm_take_focus);
}

static void update_pointer_toplevel(struct server *server,
		const struct hit_result *hit) {
	struct toplevel *entered = hit->toplevel;
	uint32_t previous_context = server->pointer_context;
	if (entered == server->pointer_toplevel) {
		if (entered != NULL && hit->context == WTWM_CONTEXT_ICONMGR &&
				previous_context != WTWM_CONTEXT_ICONMGR) {
			activate_icon_manager_entry(server, entered->icon_identity, false);
			if (server->focus_root && !entered->iconified)
				focus_toplevel(entered, entered->xwayland == NULL ||
					xwayland_accepts_input(entered), false, "iconmgr");
		}
		else if (previous_context == WTWM_CONTEXT_ICONMGR &&
				hit->context != WTWM_CONTEXT_ICONMGR) {
			server->icon_managers.active_manager_identity = 0;
			server->icon_managers.active_entry_identity = 0;
			refresh_icon_managers(server);
		}
		server->pointer_context = hit->context;
		return;
	}
	struct toplevel *left = server->pointer_toplevel;
	server->pointer_toplevel = entered;
	server->pointer_context = hit->context;
	if (previous_context == WTWM_CONTEXT_ICONMGR) {
		server->icon_managers.active_manager_identity = 0;
		server->icon_managers.active_entry_identity = 0;
		refresh_icon_managers(server);
	}
	if (server->focus_root && left != NULL && server->focus == left) {
		struct wtwm_focus_leave_result result = wtwm_focus_leave(
			&(struct wtwm_focus_leave_input){
				.focus_root = true,
				.surface = WTWM_FOCUS_SURFACE_FRAME,
				.title_focus = !server->config.no_title_focus,
				.take_focus = toplevel_supports_take_focus(left),
			});
		if (result.deactivate)
			clear_focus(server, result.set_pointer_root);
	}
	if (entered == NULL) return;
	if (hit->context == WTWM_CONTEXT_ICONMGR) {
		activate_icon_manager_entry(server, entered->icon_identity, false);
	}
	if (server->focus_root && !entered->iconified) {
		struct wtwm_focus_enter_input input = {
			.focus_root = true,
			/* A root-to-client/title transition crosses the enclosing frame
			 * first in twm's X event hierarchy. */
			.surface = WTWM_FOCUS_SURFACE_FRAME,
			.title_focus = !server->config.no_title_focus,
			.has_title = entered->decorated,
			.global_no_titlebar = server->config.no_title,
			.input_hint = entered->xwayland == NULL ||
				xwayland_input_hint_true(entered),
			.take_focus = toplevel_supports_take_focus(entered),
		};
		struct wtwm_focus_enter_result result = wtwm_focus_enter(&input);
		if (result.activate)
			focus_toplevel(entered, result.set_input_focus,
				result.send_take_focus, "frame");
	}
	if (entered->auto_raise) raise_toplevel(entered);
}

static void refresh_pointer_after_restart(struct server *server) {
	if (server->input.pointer_count == 0) {
		server->pointer_toplevel = NULL;
		server->pointer_context = 0;
		wlr_seat_pointer_clear_focus(server->seat);
		return;
	}
	struct hit_result hit = desktop_at(server, server->cursor->x,
		server->cursor->y);
	/* Re-resolve scene hit testing after rebuilding decorations without
	 * treating the refresh as a pointer crossing.  A synthetic crossing here
	 * would run focus-follows-mouse and AutoRaise, violating restart's promise
	 * to retain keyboard focus and managed stacking. */
	server->pointer_toplevel = hit.toplevel;
	server->pointer_context = hit.context;
	if (hit.surface != NULL) {
		wlr_seat_pointer_notify_enter(server->seat, hit.surface, hit.sx, hit.sy);
		wlr_seat_pointer_notify_motion(server->seat,
			server->current_input_time_ms, hit.sx, hit.sy);
		return;
	}
	const char *role = hit.on_title_button ? "Button" :
		(hit.context == WTWM_CONTEXT_TITLE ? "Title" :
		(hit.context == WTWM_CONTEXT_ICON ? "Icon" : "Frame"));
	set_cursor_role(server, role);
	wlr_seat_pointer_clear_focus(server->seat);
}

static void process_cursor_motion(struct server *server, uint32_t time_msec) {
	server->current_input_time_ms = time_msec;
	if (server->input.pointer_count == 0) {
		server->pointer_toplevel = NULL;
		server->pointer_context = 0;
		wlr_seat_pointer_clear_focus(server->seat);
		return;
	}
	if (server->cursor_mode == CURSOR_MOVE &&
			server->interaction.intent == INTERACTION_INITIAL_CONFIRM) return;
	if (server->cursor_mode == CURSOR_MOVE &&
			server->interaction.intent == INTERACTION_INITIAL_POSITION) {
		struct interaction_session *interaction = &server->interaction;
		struct wtwm_frame_geometry geometry;
		toplevel_geometry(server->grabbed, &geometry);
		if (!interaction->output_area_valid) return;
		int x = 0, y = 0;
		wtwm_placement_prompt_position(&interaction->output_area,
			server->config.dont_move_off,
			geometry.outer_width, geometry.outer_height,
			(int)server->cursor->x, (int)server->cursor->y, &x, &y);
		interaction->moved = interaction->moved ||
			x != interaction->preview.x || y != interaction->preview.y;
		interaction->preview.x = x;
		interaction->preview.y = y;
		show_interaction_outline(server);
		return;
	}
	if (server->cursor_mode == CURSOR_MOVE) {
		struct interaction_session *interaction = &server->interaction;
		int dx = (int)(server->cursor->x - interaction->pointer_start_x);
		int dy = (int)(server->cursor->y - interaction->pointer_start_y);
		if (!interaction->started && !wtwm_interaction_threshold_reached(
				server->config.move_delta, dx, dy)) return;
		interaction->started = true;
		interaction->moved = true;
		int x = (int)(server->cursor->x - interaction->grab_x);
		int y = (int)(server->cursor->y - interaction->grab_y);
		if (interaction->constrained_move) {
			if (interaction->constrained_axis == WTWM_AXIS_NONE) {
				struct wtwm_frame_geometry geometry = {0};
				if (!interaction->icon_move)
					toplevel_geometry(server->grabbed, &geometry);
				int width = interaction->icon_move ?
					interaction->original.width : geometry.outer_width;
				int height = interaction->icon_move ?
					interaction->original.height : geometry.outer_height;
				interaction->constrained_axis = wtwm_constrained_move_axis(
					width, height,
					(int)server->cursor->x - interaction->original.x,
					(int)server->cursor->y - interaction->original.y);
			}
			if (interaction->constrained_axis == WTWM_AXIS_NONE) return;
			if (interaction->constrained_axis == WTWM_AXIS_HORIZONTAL)
				y = interaction->original.y;
			else
				x = interaction->original.x;
		}
		struct wtwm_frame_geometry geometry = {0};
		if (!interaction->icon_move)
			toplevel_geometry(server->grabbed, &geometry);
		int width = interaction->icon_move ?
			interaction->original.width : geometry.outer_width;
		int height = interaction->icon_move ?
			interaction->original.height : geometry.outer_height;
		if (server->config.dont_move_off && interaction->output_area_valid) {
			int local_x = runtime_saturate_int((int64_t)x -
				interaction->output_area.x);
			int local_y = runtime_saturate_int((int64_t)y -
				interaction->output_area.y);
			wtwm_clamp_move(interaction->output_area.width,
				interaction->output_area.height, width, height,
				interaction->force_move, &local_x, &local_y);
			x = runtime_saturate_int((int64_t)interaction->output_area.x + local_x);
			y = runtime_saturate_int((int64_t)interaction->output_area.y + local_y);
		}
		interaction->preview.x = x;
		interaction->preview.y = y;
		if (interaction->opaque_move) {
			if (!interaction->raised && !server->config.no_raise_on_move) {
				raise_toplevel(server->grabbed);
				interaction->raised = true;
			}
			if (interaction->icon_move) {
				server->grabbed->icon_x = x;
				server->grabbed->icon_y = y;
				wlr_scene_node_set_position(&server->grabbed->icon_tree->node, x, y);
			} else {
				set_toplevel_position(server->grabbed, x, y);
			}
		} else {
			show_interaction_outline(server);
		}
		return;
	}
	if (server->cursor_mode == CURSOR_RESIZE) {
		struct interaction_session *interaction = &server->interaction;
		int dx = (int)(server->cursor->x - interaction->pointer_start_x);
		int dy = (int)(server->cursor->y - interaction->pointer_start_y);
		if (wtwm_interaction_threshold_reached(server->config.move_delta, dx, dy))
			interaction->moved = true;
		struct wtwm_frame_geometry geometry;
		toplevel_geometry(server->grabbed, &geometry);
		int border = geometry.border_width;
		int inner_left = interaction->original.x + border;
		int inner_top = interaction->original.y + border;
		int inner_right = inner_left + geometry.frame_width;
		int inner_bottom = inner_top + geometry.frame_height;
		if (interaction->resize_edges == WTWM_RESIZE_EDGE_NONE) {
			if (server->cursor->x <= inner_left)
				interaction->resize_edges |= WTWM_RESIZE_EDGE_LEFT;
			else if (server->cursor->x >= inner_right - 1)
				interaction->resize_edges |= WTWM_RESIZE_EDGE_RIGHT;
			if (server->cursor->y <= inner_top)
				interaction->resize_edges |= WTWM_RESIZE_EDGE_TOP;
			else if (server->cursor->y >= inner_bottom - 1)
				interaction->resize_edges |= WTWM_RESIZE_EDGE_BOTTOM;
			interaction->resize_offset_x = 0;
			interaction->resize_offset_y = 0;
		}
		uint32_t edges = interaction->resize_edges;
		if (edges == WTWM_RESIZE_EDGE_NONE) return;
		int raw_width = interaction->original.width;
		int raw_height = interaction->original.height;
		if ((edges & WTWM_RESIZE_EDGE_LEFT) != 0) {
			int edge = (int)(server->cursor->x - interaction->resize_offset_x);
			raw_width = inner_right - edge;
		} else if ((edges & WTWM_RESIZE_EDGE_RIGHT) != 0) {
			int edge = (int)(server->cursor->x - interaction->resize_offset_x);
			raw_width = edge - inner_left;
		}
		if ((edges & WTWM_RESIZE_EDGE_TOP) != 0) {
			int edge = (int)(server->cursor->y - interaction->resize_offset_y);
			raw_height = inner_bottom - edge - geometry.title_extent;
		} else if ((edges & WTWM_RESIZE_EDGE_BOTTOM) != 0) {
			int edge = (int)(server->cursor->y - interaction->resize_offset_y);
			raw_height = edge - inner_top - geometry.title_extent;
		}
		if (raw_width < 1) raw_width = 1;
		if (raw_height < 1) raw_height = 1;
		constrain_toplevel_size(server->grabbed, &raw_width, &raw_height);
		wtwm_anchor_constrained_resize(&interaction->original, edges,
			raw_width, raw_height, &interaction->preview);
		show_interaction_outline(server);
		return;
	}
	if (server->menu.tree != NULL) {
		while (!menu_contains(&server->menu, server->cursor->x,
				server->cursor->y) && server->menu.parent != NULL &&
				menu_contains(server->menu.parent, server->cursor->x,
					server->cursor->y))
			(void)pop_menu(server);
		update_menu_selection(server);
		set_cursor_role(server, "Menu");
		wlr_seat_pointer_clear_focus(server->seat);
		return;
	}
	struct hit_result hit = desktop_at(server, server->cursor->x, server->cursor->y);
	update_pointer_toplevel(server, &hit);
	if (hit.surface != NULL) {
		wlr_seat_pointer_notify_enter(server->seat, hit.surface, hit.sx, hit.sy);
		wlr_seat_pointer_notify_motion(server->seat, time_msec, hit.sx, hit.sy);
	} else {
		const char *role = hit.on_title_button ? "Button" :
			(hit.context == WTWM_CONTEXT_TITLE ? "Title" :
			(hit.context == WTWM_CONTEXT_ICON ? "Icon" : "Frame"));
		set_cursor_role(server, role);
		wlr_seat_pointer_clear_focus(server->seat);
	}
}

static struct pointer *pointer_for_wlr(struct server *server,
		const struct wlr_pointer *wlr) {
	struct pointer *pointer;
	wl_list_for_each(pointer, &server->pointers, link)
		if (pointer->wlr == wlr) return pointer;
	return NULL;
}

#ifdef WTWM_TEST_CONTROL
static const struct wtwm_input_hotplug_device *input_device_for_ordinal(
		const struct wtwm_input_hotplug_state *state, uint64_t ordinal) {
	for (size_t index = 0; index < state->device_count; ++index)
		if (state->devices[index].ordinal == ordinal) return &state->devices[index];
	return NULL;
}
#endif

static uint64_t input_focus_cookie(struct toplevel *toplevel) {
	return toplevel != NULL ? toplevel->icon_identity : 0;
}

static size_t input_held_count(const struct wtwm_input_hotplug_state *state,
		enum wtwm_input_device_type type, uint32_t code,
		bool *client_visible) {
	size_t count = 0;
	if (client_visible != NULL) *client_visible = false;
	for (size_t device_index = 0; device_index < state->device_count;
			++device_index) {
		const struct wtwm_input_hotplug_device *device =
			&state->devices[device_index];
		if (device->type != type) continue;
		const struct wtwm_input_held *held =
			type == WTWM_INPUT_DEVICE_KEYBOARD ? device->keys : device->buttons;
		size_t held_count = type == WTWM_INPUT_DEVICE_KEYBOARD ?
			device->key_count : device->button_count;
		for (size_t held_index = 0; held_index < held_count; ++held_index) {
			if (held[held_index].code != code) continue;
			if (count == 0 && client_visible != NULL)
				*client_visible = held[held_index].client_visible;
			++count;
		}
	}
	return count;
}

static bool input_device_holds(const struct wtwm_input_hotplug_state *state,
		uint64_t ordinal, enum wtwm_input_device_type type, uint32_t code) {
	for (size_t device_index = 0; device_index < state->device_count;
			++device_index) {
		const struct wtwm_input_hotplug_device *device =
			&state->devices[device_index];
		if (device->ordinal != ordinal || device->type != type) continue;
		const struct wtwm_input_held *held =
			type == WTWM_INPUT_DEVICE_KEYBOARD ? device->keys : device->buttons;
		size_t held_count = type == WTWM_INPUT_DEVICE_KEYBOARD ?
			device->key_count : device->button_count;
		for (size_t held_index = 0; held_index < held_count; ++held_index)
			if (held[held_index].code == code) return true;
		return false;
	}
	return false;
}

static void sync_input_context(struct server *server) {
	struct wtwm_input_hotplug_state *state = &server->input;
	struct toplevel *keyboard_focus = toplevel_for_surface(
		server->seat->keyboard_state.focused_surface);
	struct toplevel *pointer_focus = toplevel_for_surface(
		server->seat->pointer_state.focused_surface);
	if (state->keyboard_count > 0) {
		state->keyboard_focus_valid = keyboard_focus != NULL;
		state->keyboard_focus = input_focus_cookie(keyboard_focus);
	}
	state->pointer_focus_valid = state->pointer_count > 0 && pointer_focus != NULL;
	state->pointer_focus = state->pointer_focus_valid ?
		input_focus_cookie(pointer_focus) : 0;
	state->cursor_x = server->cursor->x;
	state->cursor_y = server->cursor->y;
	state->pointer_operation = WTWM_INPUT_POINTER_IDLE;
	state->pointer_operation_button_valid = false;
	state->pointer_operation_button = 0;
	if (server->menu.tree != NULL) {
		state->pointer_operation = WTWM_INPUT_POINTER_MENU;
	} else if (server->deferred_root_action_active) {
		state->pointer_operation = WTWM_INPUT_POINTER_DEFERRED_ACTION;
	} else if (server->grabbed != NULL) {
		if (server->interaction.intent == INTERACTION_INITIAL_POSITION ||
				server->interaction.intent == INTERACTION_INITIAL_CONFIRM ||
				server->interaction.intent == INTERACTION_INITIAL_RESIZE)
			state->pointer_operation = WTWM_INPUT_POINTER_INITIAL_PLACEMENT;
		else state->pointer_operation = server->cursor_mode == CURSOR_RESIZE ?
			WTWM_INPUT_POINTER_RESIZE : WTWM_INPUT_POINTER_MOVE;
		state->pointer_operation_button_valid =
			server->interaction.required_button_valid &&
			input_held_count(state, WTWM_INPUT_DEVICE_POINTER,
				server->interaction.required_button, NULL) != 0;
		state->pointer_operation_button =
			state->pointer_operation_button_valid ?
			server->interaction.required_button : 0;
		if (server->interaction.intent == INTERACTION_INITIAL_CONFIRM) {
			state->pointer_operation_button_valid = input_held_count(state,
				WTWM_INPUT_DEVICE_POINTER,
				server->interaction.confirming_button, NULL) != 0;
			state->pointer_operation_button =
				state->pointer_operation_button_valid ?
				server->interaction.confirming_button : 0;
		}
	}
}

static uint32_t input_capabilities(uint32_t capabilities) {
	uint32_t result = 0;
	if ((capabilities & WTWM_INPUT_CAPABILITY_KEYBOARD) != 0)
		result |= WL_SEAT_CAPABILITY_KEYBOARD;
	if ((capabilities & WTWM_INPUT_CAPABILITY_POINTER) != 0)
		result |= WL_SEAT_CAPABILITY_POINTER;
	return result;
}

static void requeue_input_initial_placement(struct server *server) {
	if (server->grabbed == NULL) return;
	clear_interaction_outline(server);
	reset_cursor(server);
}

static bool apply_input_plan(struct server *server,
		struct wtwm_input_hotplug_plan *plan) {
	if (!wtwm_input_hotplug_plan_apply(&server->input, plan)) return false;
	for (size_t index = 0; index < plan->key_transition_count; ++index) {
		const struct wtwm_input_transition *transition =
			&plan->key_transitions[index];
		struct wlr_keyboard_key_event event = {
			.time_msec = server->current_input_time_ms,
			.keycode = transition->code,
			.update_state = true,
			.state = transition->pressed ? WL_KEYBOARD_KEY_STATE_PRESSED :
				WL_KEYBOARD_KEY_STATE_RELEASED,
		};
		wlr_keyboard_notify_key(&server->aggregate_keyboard, &event);
		wlr_seat_keyboard_notify_key(server->seat, event.time_msec,
			event.keycode, event.state);
	}
	if (plan->recompute_seat_modifiers)
		wlr_seat_keyboard_notify_modifiers(server->seat,
			&server->aggregate_keyboard.modifiers);
	for (size_t index = 0; index < plan->button_transition_count; ++index) {
		const struct wtwm_input_transition *transition =
			&plan->button_transitions[index];
		wlr_seat_pointer_notify_button(server->seat,
			server->current_input_time_ms, transition->code,
			transition->pressed ? WL_POINTER_BUTTON_STATE_PRESSED :
				WL_POINTER_BUTTON_STATE_RELEASED);
	}
	if (plan->close_menu) {
		hide_menu(server);
		memset(&server->continuation, 0, sizeof(server->continuation));
	}
	if (plan->cancel_deferred_action)
		server->deferred_root_action_active = false;
	if (plan->abort_move_resize) finish_interactive(server, true);
	if (plan->requeue_initial_placement)
		requeue_input_initial_placement(server);
	if (plan->clear_pointer_focus) {
		server->pointer_toplevel = NULL;
		server->pointer_context = 0;
		wlr_seat_pointer_clear_focus(server->seat);
	}
	if ((plan->capabilities_before & WTWM_INPUT_CAPABILITY_KEYBOARD) != 0 &&
			(plan->capabilities_after & WTWM_INPUT_CAPABILITY_KEYBOARD) == 0)
		wlr_seat_keyboard_clear_focus(server->seat);
	if (plan->capabilities_changed)
		wlr_seat_set_capabilities(server->seat,
			input_capabilities(plan->capabilities_after));
	struct wlr_surface *keyboard_surface =
		server->seat->keyboard_state.focused_surface;
	if (keyboard_surface == NULL && server->focus != NULL)
		keyboard_surface = toplevel_surface(server->focus);
	if (plan->reassert_keyboard_focus && keyboard_surface != NULL)
		wlr_seat_keyboard_notify_enter(server->seat, keyboard_surface,
			server->aggregate_keyboard.keycodes,
			server->aggregate_keyboard.num_keycodes,
			&server->aggregate_keyboard.modifiers);
	if (plan->refresh_pointer_focus)
		refresh_pointer_after_restart(server);
	if ((plan->requeue_initial_placement || plan->refresh_pointer_focus) &&
			server->input.pointer_count != 0)
		start_next_initial_placement(server);
	return true;
}

static bool plan_pointer_motion(struct server *server, uint64_t ordinal) {
	if (server->input_plan == NULL) return false;
	sync_input_context(server);
	wtwm_input_hotplug_plan_init(server->input_plan);
	return wtwm_input_hotplug_plan_pointer_motion(&server->input, ordinal,
		server->cursor->x, server->cursor->y, server->input_plan) &&
		apply_input_plan(server, server->input_plan);
}

static void cursor_motion(struct wl_listener *listener, void *data) {
	struct server *server = wl_container_of(listener, server, cursor_motion);
	struct wlr_pointer_motion_event *event = data;
	wlr_cursor_move(server->cursor, &event->pointer->base, event->delta_x, event->delta_y);
	struct pointer *pointer = pointer_for_wlr(server, event->pointer);
	if (pointer != NULL) (void)plan_pointer_motion(server, pointer->input_ordinal);
	process_cursor_motion(server, event->time_msec);
}

static void cursor_motion_absolute(struct wl_listener *listener, void *data) {
	struct server *server = wl_container_of(listener, server, cursor_motion_absolute);
	struct wlr_pointer_motion_absolute_event *event = data;
	wlr_cursor_warp_absolute(server->cursor, &event->pointer->base, event->x, event->y);
	struct pointer *pointer = pointer_for_wlr(server, event->pointer);
	if (pointer != NULL) (void)plan_pointer_motion(server, pointer->input_ordinal);
	process_cursor_motion(server, event->time_msec);
}

static unsigned twm_button(uint32_t button) {
	if (button == BTN_LEFT) return 1;
	if (button == BTN_MIDDLE) return 2;
	if (button == BTN_RIGHT) return 3;
	return button >= BTN_MOUSE ? button - BTN_MOUSE + 1 : 0;
}

static void begin_initial_resize(struct server *server) {
	struct toplevel *toplevel = server->grabbed;
	if (toplevel == NULL) return;
	struct wtwm_frame_geometry geometry;
	toplevel_geometry(toplevel, &geometry);
	server->interaction.intent = INTERACTION_INITIAL_RESIZE;
	server->cursor_mode = CURSOR_RESIZE;
	server->interaction.original = server->interaction.preview;
	server->interaction.resize_edges = WTWM_RESIZE_EDGE_NONE;
	server->interaction.resize_offset_x = 0;
	server->interaction.resize_offset_y = 0;
	double center_x = server->interaction.preview.x + geometry.outer_width / 2.0;
	double center_y = server->interaction.preview.y + geometry.outer_height / 2.0;
	wlr_cursor_warp_closest(server->cursor, NULL, center_x, center_y);
	set_cursor_role(server, "Resize");
	server->interaction.pointer_start_x = server->cursor->x;
	server->interaction.pointer_start_y = server->cursor->y;
	server->interaction.required_button = server->dispatch_pointer_button;
	server->interaction.required_button_valid =
		server->dispatch_pointer_button_valid;
	show_interaction_outline(server);
}

static void fill_initial_placement(struct server *server) {
	struct toplevel *toplevel = server->grabbed;
	if (toplevel == NULL) return;
	if (!server->interaction.output_area_valid) return;
	struct wtwm_frame_geometry geometry;
	toplevel_geometry(toplevel, &geometry);
	int width = toplevel->width;
	int height = toplevel->height;
	wtwm_placement_fill_size(&server->interaction.output_area,
		server->interaction.preview.x,
		server->interaction.preview.y,
		geometry.outer_width - toplevel->width,
		geometry.outer_height - toplevel->height, &width, &height);
	constrain_toplevel_size(toplevel, &width, &height);
	server->interaction.preview.width = width;
	server->interaction.preview.height = height;
	server->interaction.moved = true;
	show_interaction_outline(server);
	finish_initial_placement(server);
}

static bool handle_active_interaction_button(struct server *server,
		const struct wlr_pointer_button_event *event) {
	struct interaction_session *interaction = &server->interaction;
	if (interaction->intent == INTERACTION_MENU_POSITION) {
		if (event->state == WL_POINTER_BUTTON_STATE_PRESSED)
			finish_interactive(server, false);
		return true;
	}
	if (interaction->intent == INTERACTION_INITIAL_POSITION) {
		if (event->state != WL_POINTER_BUTTON_STATE_PRESSED) return true;
		switch (wtwm_placement_button(twm_button(event->button))) {
		case WTWM_PLACEMENT_BUTTON_CONFIRM:
			interaction->intent = INTERACTION_INITIAL_CONFIRM;
			interaction->confirming_button = event->button;
			interaction->required_button = event->button;
			interaction->required_button_valid = true;
			test_trace_toplevel_event_at(server->grabbed, "confirm", "placement",
				interaction->preview.x, interaction->preview.y,
				interaction->preview.width, interaction->preview.height);
			break;
		case WTWM_PLACEMENT_BUTTON_RESIZE:
			begin_initial_resize(server);
			break;
		case WTWM_PLACEMENT_BUTTON_FILL:
			fill_initial_placement(server);
			break;
		case WTWM_PLACEMENT_BUTTON_IGNORE:
			break;
		}
		return true;
	}
	if (interaction->intent == INTERACTION_INITIAL_CONFIRM) {
		if (event->state == WL_POINTER_BUTTON_STATE_RELEASED &&
				event->button == interaction->confirming_button)
			finish_initial_placement(server);
		return true;
	}
	if (interaction->intent == INTERACTION_INITIAL_RESIZE) {
		if (event->state == WL_POINTER_BUTTON_STATE_RELEASED)
			finish_initial_placement(server);
		return true;
	}
	finish_interactive(server,
		event->state == WL_POINTER_BUTTON_STATE_PRESSED);
	return true;
}

static bool dispatch_cursor_button(struct server *server,
		const struct wlr_pointer_button_event *event) {
	if (server->grabbed != NULL) {
		handle_active_interaction_button(server, event);
		return false;
	}
	if (event->state == WL_POINTER_BUTTON_STATE_PRESSED)
		server->last_interaction_moved = false;
	if (server->menu.tree != NULL) {
		if (event->state == WL_POINTER_BUTTON_STATE_PRESSED) {
			hide_menu(server);
			return false;
		}
		if (event->state == WL_POINTER_BUTTON_STATE_RELEASED) {
			int selected = menu_item_at(server);
			struct wtwm_action action = {0};
			struct toplevel *target = server->menu.target;
			bool windows_menu = server->menu.definition == &server->windows_menu;
			if (windows_menu && selected > 0 &&
					(size_t)selected < server->windows_menu.item_count)
				target = server->windows_menu_targets[selected];
			bool activate = selected >= 0 &&
				server->menu.definition->items[selected].action.type != WTWM_ACTION_TITLE &&
				server->menu.definition->items[selected].action.type != WTWM_ACTION_MENU;
			if (activate) action = windows_menu ? server->config.window_function :
				server->menu.definition->items[selected].action;
			hide_menu(server);
			if (activate && windows_menu && action.type == WTWM_ACTION_NOP) {
				set_toplevel_iconified(target, false);
				raise_toplevel(target);
			} else if (activate && (action.type == WTWM_ACTION_MOVE ||
					action.type == WTWM_ACTION_FORCEMOVE)) {
				if (target != NULL) {
					begin_menu_position(target,
						action.type == WTWM_ACTION_FORCEMOVE,
						server->current_input_time_ms);
				} else {
					server->deferred_root_action = action;
					server->deferred_root_action_active = true;
				}
			} else if (activate) {
				execute_action(server, target, &action,
					target != NULL ? WTWM_CONTEXT_FRAME : WTWM_CONTEXT_ROOT);
			}
		}
		return false;
	}
	struct hit_result hit = desktop_at(server, server->cursor->x, server->cursor->y);
	if (event->state == WL_POINTER_BUTTON_STATE_RELEASED) {
		if (server->icon_manager_down_identity != 0) {
			server->icon_manager_down_identity = 0;
			refresh_icon_managers(server);
		}
		return hit.surface != NULL;
	}
	if (hit.context == WTWM_CONTEXT_ICONMGR && hit.toplevel != NULL) {
		server->icon_manager_down_identity = hit.toplevel->icon_identity;
		refresh_icon_managers(server);
	}
	if (server->deferred_root_action_active) {
		struct wtwm_action action = server->deferred_root_action;
		server->deferred_root_action_active = false;
		if (hit.toplevel != NULL)
			execute_action(server, hit.toplevel, &action, hit.context);
		return false;
	}
	bool handled = false;
	if (hit.on_title_button && event->button == BTN_LEFT &&
			hit.title_button_index < hit.toplevel->title_button_count) {
		const struct wtwm_action *action =
			&hit.toplevel->title_buttons[hit.title_button_index].action;
		if (action->type == WTWM_ACTION_RESIZE) {
			begin_interactive(hit.toplevel, CURSOR_RESIZE,
				WLR_EDGE_RIGHT | WLR_EDGE_BOTTOM, false, true, event->time_msec);
		} else execute_pointer_action(server, hit.toplevel, action,
			WTWM_CONTEXT_TITLE);
		handled = true;
	}
	if (!handled) handled = dispatch_binding(server, WTWM_BINDING_BUTTON,
		twm_button(event->button), NULL, hit.context, hit.toplevel);
	if (!handled && hit.context == WTWM_CONTEXT_TITLE && event->button == BTN_LEFT) {
		begin_interactive(hit.toplevel, CURSOR_MOVE, 0, false, true,
			event->time_msec);
		handled = true;
	}
	if (!handled && server->config.default_function.type != WTWM_ACTION_NOP) {
		execute_pointer_action(server, hit.toplevel, &server->config.default_function,
			hit.context);
		handled = true;
	}
	return !handled && hit.surface != NULL;
}

static void cursor_button(struct wl_listener *listener, void *data) {
	struct server *server = wl_container_of(listener, server, cursor_button);
	struct wlr_pointer_button_event *event = data;
	struct pointer *pointer = pointer_for_wlr(server, event->pointer);
	if (pointer == NULL || server->input_plan == NULL) return;
	server->current_input_time_ms = event->time_msec;
	server->dispatch_pointer_button = event->button;
	server->dispatch_pointer_button_valid = true;
	bool inherited_visible = false;
	size_t holders = input_held_count(&server->input,
		WTWM_INPUT_DEVICE_POINTER, event->button, &inherited_visible);
	bool source_holds = input_device_holds(&server->input,
		pointer->input_ordinal, WTWM_INPUT_DEVICE_POINTER, event->button);
	bool dispatch = event->state == WL_POINTER_BUTTON_STATE_PRESSED ?
		holders == 0 : source_holds && holders == 1;
	bool client_visible = event->state == WL_POINTER_BUTTON_STATE_PRESSED &&
		holders != 0 ? inherited_visible : false;
	if (dispatch) client_visible = dispatch_cursor_button(server, event);
	sync_input_context(server);
	wtwm_input_hotplug_plan_init(server->input_plan);
	bool built = event->state == WL_POINTER_BUTTON_STATE_PRESSED ?
		wtwm_input_hotplug_plan_button_press(&server->input,
			pointer->input_ordinal, event->button, client_visible,
			server->input_plan) :
		wtwm_input_hotplug_plan_button_release(&server->input,
			pointer->input_ordinal, event->button, server->input_plan);
	if (built) (void)apply_input_plan(server, server->input_plan);
	server->dispatch_pointer_button_valid = false;
}

static void cursor_axis(struct wl_listener *listener, void *data) {
	struct server *server = wl_container_of(listener, server, cursor_axis);
	struct wlr_pointer_axis_event *event = data;
	struct pointer *pointer = pointer_for_wlr(server, event->pointer);
	if (pointer == NULL) return;
	server->current_input_time_ms = event->time_msec;
	(void)plan_pointer_motion(server, pointer->input_ordinal);
	wlr_seat_pointer_notify_axis(server->seat, event->time_msec, event->orientation,
		event->delta, event->delta_discrete, event->source, event->relative_direction);
}

static void cursor_frame(struct wl_listener *listener, void *data) {
	(void)data;
	struct server *server = wl_container_of(listener, server, cursor_frame);
	wlr_seat_pointer_notify_frame(server->seat);
}

static void detach_runtime_listeners(struct server *server) {
	wl_list_remove(&server->output_layout_change.link);
	wl_list_remove(&server->new_output.link);
	wl_list_remove(&server->new_toplevel.link);
	wl_list_remove(&server->new_popup.link);
	wl_list_remove(&server->new_decoration.link);
	wl_list_remove(&server->cursor_motion.link);
	wl_list_remove(&server->cursor_motion_absolute.link);
	wl_list_remove(&server->cursor_button.link);
	wl_list_remove(&server->cursor_axis.link);
	wl_list_remove(&server->cursor_frame.link);
	wl_list_remove(&server->new_input.link);
	wl_list_remove(&server->request_cursor.link);
	wl_list_remove(&server->request_selection.link);
	wl_list_remove(&server->request_primary_selection.link);
	wl_list_remove(&server->request_start_drag.link);
}

static void keyboard_modifiers(struct wl_listener *listener, void *data) {
	(void)data;
	struct keyboard *keyboard = wl_container_of(listener, keyboard, modifiers);
	struct server *server = keyboard->server;
	if (server->input_plan == NULL) return;
	struct wtwm_input_modifiers modifiers = {
		.depressed = keyboard->wlr->modifiers.depressed,
		.latched = keyboard->wlr->modifiers.latched,
		.locked = keyboard->wlr->modifiers.locked,
		.group = keyboard->wlr->modifiers.group,
	};
	sync_input_context(server);
	wtwm_input_hotplug_plan_init(server->input_plan);
	if (wtwm_input_hotplug_plan_modifiers(&server->input,
			keyboard->input_ordinal, modifiers, server->input_plan))
		(void)apply_input_plan(server, server->input_plan);
}

static void keyboard_key(struct wl_listener *listener, void *data) {
	struct keyboard *keyboard = wl_container_of(listener, keyboard, key);
	struct server *server = keyboard->server;
	struct wlr_keyboard_key_event *event = data;
	server->current_input_time_ms = event->time_msec;
	uint32_t keycode = event->keycode + 8;
	const xkb_keysym_t *symbols = NULL;
	int count = xkb_state_key_get_syms(keyboard->wlr->xkb_state, keycode, &symbols);
	bool inherited_visible = false;
	size_t holders = input_held_count(&server->input,
		WTWM_INPUT_DEVICE_KEYBOARD, event->keycode, &inherited_visible);
	bool handled = holders != 0 && !inherited_visible;
	if (event->state == WL_KEYBOARD_KEY_STATE_PRESSED && holders == 0) {
		struct wlr_surface *focused = server->seat->keyboard_state.focused_surface;
		struct toplevel *toplevel = toplevel_for_surface(focused);
		uint32_t context = toplevel ? WTWM_CONTEXT_WINDOW : WTWM_CONTEXT_ROOT;
		if (server->pointer_context == WTWM_CONTEXT_ICONMGR &&
				server->pointer_toplevel != NULL) {
			toplevel = server->pointer_toplevel;
			context = WTWM_CONTEXT_ICONMGR;
		}
		for (int i = 0; i < count && !handled; ++i) {
			if (symbols[i] >= XKB_KEY_XF86Switch_VT_1 &&
					symbols[i] <= XKB_KEY_XF86Switch_VT_12 &&
					server->session != NULL) {
				(void)wlr_session_change_vt(server->session,
					(unsigned)(symbols[i] - XKB_KEY_XF86Switch_VT_1 + 1));
				handled = true;
				continue;
			}
			char name[128];
			xkb_keysym_get_name(symbols[i], name, sizeof(name));
			handled = dispatch_binding(server, WTWM_BINDING_KEY, 0, name, context, toplevel);
			if (!handled && (current_modifiers(server) & WTWM_MOD_META1) &&
				symbols[i] == XKB_KEY_Escape) {
				wlr_log(WLR_INFO, "%s", "emergency Alt+Escape exit");
				wl_display_terminate(server->display);
				handled = true;
			}
		}
	}
	if (server->input_plan == NULL) return;
	bool client_visible = holders != 0 ? inherited_visible : !handled;
	if (event->state == WL_KEYBOARD_KEY_STATE_PRESSED && client_visible &&
			holders == 0 &&
			server->aggregate_keyboard.num_keycodes >= WLR_KEYBOARD_KEYS_CAP) {
		bool aggregate_holds = false;
		for (size_t index = 0;
				index < server->aggregate_keyboard.num_keycodes; ++index)
			if (server->aggregate_keyboard.keycodes[index] == event->keycode)
				aggregate_holds = true;
		if (!aggregate_holds) {
			client_visible = false;
			wlr_log(WLR_ERROR,
				"aggregate keyboard capacity dropped key %u", event->keycode);
		}
	}
	sync_input_context(server);
	wtwm_input_hotplug_plan_init(server->input_plan);
	bool built = event->state == WL_KEYBOARD_KEY_STATE_PRESSED ?
		wtwm_input_hotplug_plan_key_press(&server->input,
			keyboard->input_ordinal, event->keycode, client_visible,
			server->input_plan) :
		wtwm_input_hotplug_plan_key_release(&server->input,
			keyboard->input_ordinal, event->keycode, server->input_plan);
	if (built) (void)apply_input_plan(server, server->input_plan);
}

static void keyboard_destroy(struct wl_listener *listener, void *data) {
	(void)data;
	struct keyboard *keyboard = wl_container_of(listener, keyboard, destroy);
	struct server *server = keyboard->server;
	if (!server->shutting_down && server->input_plan != NULL
#ifdef WTWM_TEST_CONTROL
			&& !server->test_control.clearing_inputs
#endif
			) {
		sync_input_context(server);
		wtwm_input_hotplug_plan_init(server->input_plan);
		if (wtwm_input_hotplug_plan_remove(&server->input,
				keyboard->input_ordinal, server->input_plan))
			(void)apply_input_plan(server, server->input_plan);
	}
	wl_list_remove(&keyboard->modifiers.link);
	wl_list_remove(&keyboard->key.link);
	wl_list_remove(&keyboard->destroy.link);
	wl_list_remove(&keyboard->link);
	free(keyboard);
}

static bool configure_keyboard(struct wlr_keyboard *keyboard) {
	struct xkb_context *context = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
	if (context == NULL) return false;
	struct xkb_keymap *keymap = xkb_keymap_new_from_names(context, NULL,
		XKB_KEYMAP_COMPILE_NO_FLAGS);
	bool configured = keymap != NULL && wlr_keyboard_set_keymap(keyboard, keymap);
	if (keymap != NULL) xkb_keymap_unref(keymap);
	xkb_context_unref(context);
	if (!configured) return false;
	wlr_keyboard_set_repeat_info(keyboard, 25, 600);
	return true;
}

static bool input_name_unique(const struct wtwm_input_hotplug_state *state,
		const char *name) {
	for (size_t index = 0; index < state->device_count; ++index)
		if (strcmp(state->devices[index].name, name) == 0) return false;
	return true;
}

static bool allocate_input_name(struct server *server, const char *requested,
		char name[WTWM_INPUT_NAME_MAX]) {
	const char *base = requested != NULL && requested[0] != '\0' ? requested :
		"unnamed-input";
	if (strlen(base) >= WTWM_INPUT_NAME_MAX) base = "unnamed-input";
	if (input_name_unique(&server->input, base)) {
		(void)snprintf(name, WTWM_INPUT_NAME_MAX, "%s", base);
		return true;
	}
	for (uint64_t suffix = 2; suffix < UINT64_C(1000000); ++suffix) {
		int written = snprintf(name, WTWM_INPUT_NAME_MAX, "%s#%" PRIu64,
			base, suffix);
		if (written > 0 && written < WTWM_INPUT_NAME_MAX &&
				input_name_unique(&server->input, name)) return true;
	}
	return false;
}

static bool new_keyboard(struct server *server, struct wlr_input_device *device,
		const char *requested_name) {
	struct keyboard *keyboard = calloc(1, sizeof(*keyboard));
	if (keyboard == NULL || server->input_plan == NULL) {
		free(keyboard);
		return false;
	}
	keyboard->server = server;
	keyboard->wlr = wlr_keyboard_from_input_device(device);
	if (!configure_keyboard(keyboard->wlr)) {
		free(keyboard);
		return false;
	}
	char name[WTWM_INPUT_NAME_MAX];
	if (!allocate_input_name(server, requested_name, name)) {
		free(keyboard);
		return false;
	}
	sync_input_context(server);
	wtwm_input_hotplug_plan_init(server->input_plan);
	if (!wtwm_input_hotplug_plan_add(&server->input, name,
			WTWM_INPUT_DEVICE_KEYBOARD, server->input_plan)) {
		free(keyboard);
		return false;
	}
	keyboard->input_ordinal = server->input_plan->device_ordinal;
	if (!apply_input_plan(server, server->input_plan)) {
		free(keyboard);
		return false;
	}
	keyboard->modifiers.notify = keyboard_modifiers;
	wl_signal_add(&keyboard->wlr->events.modifiers, &keyboard->modifiers);
	keyboard->key.notify = keyboard_key;
	wl_signal_add(&keyboard->wlr->events.key, &keyboard->key);
	keyboard->destroy.notify = keyboard_destroy;
	wl_signal_add(&device->events.destroy, &keyboard->destroy);
	wl_list_insert(&server->keyboards, &keyboard->link);
	return true;
}

static void pointer_destroy(struct wl_listener *listener, void *data) {
	(void)data;
	struct pointer *pointer = wl_container_of(listener, pointer, destroy);
	struct server *server = pointer->server;
	if (!server->shutting_down && server->input_plan != NULL
#ifdef WTWM_TEST_CONTROL
			&& !server->test_control.clearing_inputs
#endif
			) {
		sync_input_context(server);
		wtwm_input_hotplug_plan_init(server->input_plan);
		if (wtwm_input_hotplug_plan_remove(&server->input,
				pointer->input_ordinal, server->input_plan))
			(void)apply_input_plan(server, server->input_plan);
	}
	wl_list_remove(&pointer->destroy.link);
	wl_list_remove(&pointer->link);
	free(pointer);
}

static bool new_pointer(struct server *server, struct wlr_input_device *device,
		const char *requested_name) {
	struct pointer *pointer = calloc(1, sizeof(*pointer));
	if (pointer == NULL || server->input_plan == NULL) {
		free(pointer);
		return false;
	}
	pointer->server = server;
	pointer->wlr = wlr_pointer_from_input_device(device);
	char name[WTWM_INPUT_NAME_MAX];
	if (!allocate_input_name(server, requested_name, name)) {
		free(pointer);
		return false;
	}
	sync_input_context(server);
	wtwm_input_hotplug_plan_init(server->input_plan);
	if (!wtwm_input_hotplug_plan_add(&server->input, name,
			WTWM_INPUT_DEVICE_POINTER, server->input_plan)) {
		free(pointer);
		return false;
	}
	pointer->input_ordinal = server->input_plan->device_ordinal;
	if (!apply_input_plan(server, server->input_plan)) {
		free(pointer);
		return false;
	}
	wlr_cursor_attach_input_device(server->cursor, device);
	pointer->destroy.notify = pointer_destroy;
	wl_signal_add(&device->events.destroy, &pointer->destroy);
	wl_list_insert(&server->pointers, &pointer->link);
	return true;
}

static void new_input(struct wl_listener *listener, void *data) {
	struct server *server = wl_container_of(listener, server, new_input);
	struct wlr_input_device *device = data;
	bool accepted = false;
	if (device->type == WLR_INPUT_DEVICE_KEYBOARD)
		accepted = new_keyboard(server, device, device->name);
	else if (device->type == WLR_INPUT_DEVICE_POINTER)
		accepted = new_pointer(server, device, device->name);
	if (!accepted && (device->type == WLR_INPUT_DEVICE_KEYBOARD ||
			device->type == WLR_INPUT_DEVICE_POINTER))
		wlr_log(WLR_ERROR, "failed to register input device %s",
			device->name != NULL ? device->name : "unnamed-input");
}

static void finish_input_adapter(struct server *server) {
	if (server->aggregate_keyboard_initialized) {
		wlr_keyboard_finish(&server->aggregate_keyboard);
		server->aggregate_keyboard_initialized = false;
	}
	free(server->input_plan);
	server->input_plan = NULL;
}

static void request_cursor(struct wl_listener *listener, void *data) {
	struct server *server = wl_container_of(listener, server, request_cursor);
	struct wlr_seat_pointer_request_set_cursor_event *event = data;
	if (event == NULL || event->seat_client == NULL ||
			server->seat->pointer_state.focused_client != event->seat_client ||
			!wlr_seat_client_validate_event_serial(event->seat_client,
				event->serial) ||
			!wtwm_client_point_in_bounds(event->hotspot_x, event->hotspot_y)) {
		wlr_log(WLR_DEBUG,
			"event=client_request protocol=wl_pointer action=set_cursor "
			"outcome=rejected reason=focus_serial_or_hotspot serial=%" PRIu32,
			event != NULL ? event->serial : 0);
		return;
	}
	server->cursor_role[0] = '\0';
	wlr_cursor_set_surface(server->cursor, event->surface, event->hotspot_x,
		event->hotspot_y);
}

static void request_selection(struct wl_listener *listener, void *data) {
	struct server *server = wl_container_of(listener, server, request_selection);
	struct wlr_seat_request_set_selection_event *event = data;
	if (event == NULL || event->serial == 0) {
		wlr_log(WLR_DEBUG, "%s",
			"event=client_request protocol=wl_data_device action=set_selection "
			"outcome=rejected reason=invalid_serial serial=0");
		return;
	}
	wlr_seat_set_selection(server->seat, event->source, event->serial);
}

static void request_primary_selection(struct wl_listener *listener, void *data) {
	struct server *server =
		wl_container_of(listener, server, request_primary_selection);
	struct wlr_seat_request_set_primary_selection_event *event = data;
	if (event == NULL || event->serial == 0) {
		wlr_log(WLR_DEBUG, "%s",
			"event=client_request protocol=primary_selection action=set_selection "
			"outcome=rejected reason=invalid_serial serial=0");
		return;
	}
	wlr_seat_set_primary_selection(server->seat, event->source, event->serial);
}

static void destroy_rejected_drag(struct server *server, struct wlr_drag *drag,
		uint32_t serial) {
	if (drag == NULL) return;
	if (drag->source != NULL) {
		wlr_data_source_destroy(drag->source);
		return;
	}
	/* wlroots exposes no public destructor for an unstarted, source-less drag.
	 * Enter and immediately cancel only its keyboard-only lifecycle so the
	 * rejected object is reclaimed without granting a pointer or touch grab. */
	wlr_seat_start_drag(server->seat, drag, serial);
	wlr_seat_keyboard_end_grab(server->seat);
}

static void request_start_drag(struct wl_listener *listener, void *data) {
	struct server *server =
		wl_container_of(listener, server, request_start_drag);
	struct wlr_seat_request_start_drag_event *event = data;
	struct wlr_drag *drag = event != NULL ? event->drag : NULL;
	bool ownership_valid = drag != NULL && drag->seat == server->seat &&
		drag->seat_client != NULL && drag->seat_client->seat == server->seat &&
		event->origin != NULL &&
		wl_resource_get_client(event->origin->resource) ==
			drag->seat_client->client;
	bool pointer_valid = ownership_valid &&
		server->seat->pointer_state.focused_client == drag->seat_client &&
		server->seat->pointer_state.grab_serial == event->serial &&
		wlr_seat_validate_pointer_grab_serial(server->seat, event->origin,
			event->serial);
	struct wlr_touch_point *touch_point = NULL;
	bool touch_valid = ownership_valid && !pointer_valid &&
		server->seat->touch_state.grab_serial == event->serial &&
		wlr_seat_validate_touch_grab_serial(server->seat, event->origin,
			event->serial, &touch_point) && touch_point != NULL &&
		touch_point->client == drag->seat_client;
	if (pointer_valid) {
		wlr_seat_start_pointer_drag(server->seat, drag, event->serial);
		wlr_log(WLR_DEBUG,
			"event=client_request protocol=wl_data_device action=start_drag "
			"outcome=accepted input=pointer serial=%" PRIu32, event->serial);
		return;
	}
	if (touch_valid) {
		wlr_seat_start_touch_drag(server->seat, drag, event->serial,
			touch_point);
		wlr_log(WLR_DEBUG,
			"event=client_request protocol=wl_data_device action=start_drag "
			"outcome=accepted input=touch serial=%" PRIu32, event->serial);
		return;
	}
	wlr_log(WLR_DEBUG,
		"event=client_request protocol=wl_data_device action=start_drag "
		"outcome=rejected reason=%s serial=%" PRIu32,
		ownership_valid ? "grab" : "origin_or_client",
		event != NULL ? event->serial : 0);
	destroy_rejected_drag(server, drag, event != NULL ? event->serial : 0);
}

static bool render_output(struct output *output) {
	struct wlr_scene_output *scene_output = wlr_scene_get_scene_output(
		output->server->scene, output->wlr);
	if (scene_output == NULL || !wlr_scene_output_commit(scene_output, NULL))
		return false;
	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	wlr_scene_output_send_frame_done(scene_output, &now);
	++output->server->frame_sequence;
	return true;
}

static void output_frame(struct wl_listener *listener, void *data) {
	(void)data;
	struct output *output = wl_container_of(listener, output, frame);
	render_output(output);
}

static bool attach_output_layout(struct output *output) {
	if (output->in_layout) return true;
	struct wlr_output_layout_output *layout_output;
	if (output->layout_position_known && !output->layout_auto) {
		layout_output = wlr_output_layout_add(output->server->output_layout,
			output->wlr, output->layout_x, output->layout_y);
	} else {
		layout_output =
			wlr_output_layout_add_auto(output->server->output_layout, output->wlr);
	}
	if (layout_output == NULL) return false;
	if (output->scene_output == NULL) {
		wlr_output_layout_remove(output->server->output_layout, output->wlr);
		return false;
	}
	wlr_scene_output_layout_add_output(output->server->scene_layout,
		layout_output, output->scene_output);
	output->in_layout = true;
	return true;
}

static void detach_output_layout(struct output *output) {
	if (!output->in_layout) return;
	struct wlr_output_layout_output *layout_output =
		wlr_output_layout_get(output->server->output_layout, output->wlr);
	if (layout_output != NULL) {
		output->layout_position_known = true;
		output->layout_auto = layout_output->auto_configured;
		output->layout_x = layout_output->x;
		output->layout_y = layout_output->y;
	}
	output->in_layout = false;
	wlr_output_layout_remove(output->server->output_layout, output->wlr);
}

static bool commit_output_state(struct output *output,
		const struct wlr_output_state *state) {
	struct server *server = output->server;
	bool old_enabled = output->wlr->enabled;
	int old_width = output->wlr->width;
	int old_height = output->wlr->height;
	int old_refresh = output->wlr->refresh;
	float old_scale = output->wlr->scale;
	enum wl_output_transform old_transform = output->wlr->transform;

	if (!begin_output_topology_mutation(server)) {
		finish_output_topology_mutation(server, false);
		return false;
	}
	if (!wlr_output_commit_state(output->wlr, state)) {
		finish_output_topology_mutation(server, false);
		return false;
	}
	bool attached = true;
	if (output->wlr->enabled) {
		attached = attach_output_layout(output);
	} else {
		detach_output_layout(output);
	}
	if (!attached) {
		wlr_log(WLR_ERROR, "unable to attach enabled output %s to layout",
			output->wlr->name);
		if (!old_enabled) {
			struct wlr_output_state rollback;
			wlr_output_state_init(&rollback);
			wlr_output_state_set_enabled(&rollback, false);
			if (!wlr_output_commit_state(output->wlr, &rollback))
				wlr_log(WLR_ERROR, "unable to roll back output %s enable",
					output->wlr->name);
			wlr_output_state_finish(&rollback);
		}
	}
	bool changed = output->wlr->enabled != old_enabled ||
		output->wlr->width != old_width || output->wlr->height != old_height ||
		output->wlr->refresh != old_refresh || output->wlr->scale != old_scale ||
		output->wlr->transform != old_transform;
	finish_output_topology_mutation(server, changed);
	return attached;
}

static void output_request_state(struct wl_listener *listener, void *data) {
	struct output *output = wl_container_of(listener, output, request_state);
	const struct wlr_output_event_request_state *event = data;
	if (!commit_output_state(output, event->state))
		wlr_log(WLR_ERROR, "unable to commit requested state for output %s",
			output->wlr->name);
}

static void output_background_destroy(struct wl_listener *listener, void *data) {
	(void)data;
	struct output *output = wl_container_of(listener, output,
		background_destroy);
	output->background = NULL;
	wl_list_remove(&output->background_destroy.link);
	wl_list_init(&output->background_destroy.link);
}

static void output_scene_output_destroy(struct wl_listener *listener, void *data) {
	(void)data;
	struct output *output = wl_container_of(listener, output,
		scene_output_destroy);
	output->scene_output = NULL;
	wl_list_remove(&output->scene_output_destroy.link);
	wl_list_init(&output->scene_output_destroy.link);
}

static void output_destroy(struct wl_listener *listener, void *data) {
	(void)data;
	struct output *output = wl_container_of(listener, output, destroy);
	struct server *server = output->server;
	(void)begin_output_topology_mutation(server);
	detach_output_layout(output);
	/* wlroots 0.20 requires every output event listener to be gone when the
	 * backend finishes the output. Destroying our scene output here also sends
	 * the matching surface leaves before topology restoration can run. */
	if (output->scene_output != NULL)
		wlr_scene_output_destroy(output->scene_output);
	wl_list_remove(&output->frame.link);
	wl_list_remove(&output->request_state.link);
	wl_list_remove(&output->destroy.link);
	wl_list_remove(&output->link);
	if (server->screen_warp_previous_output == output) {
		server->screen_warp_previous_output = NULL;
		server->screen_warp.previous = -1;
	}
	if (output->background != NULL)
		wlr_scene_node_destroy(&output->background->node);
	finish_output_topology_mutation(server, true);
	wtwm_output_identity_finish(&output->identity);
	free(output);
}

static bool next_output_announcement_ordinal(struct server *server,
		uint64_t *ordinal) {
	if (server->output_announcement_ordinal_exhausted || ordinal == NULL)
		return false;
	*ordinal = server->next_output_announcement_ordinal;
	if (*ordinal == UINT64_MAX)
		server->output_announcement_ordinal_exhausted = true;
	else
		++server->next_output_announcement_ordinal;
	return true;
}

static void new_output(struct wl_listener *listener, void *data) {
	struct server *server = wl_container_of(listener, server, new_output);
	struct wlr_output *wlr_output = data;
	struct output *output = calloc(1, sizeof(*output));
	if (output == NULL) return;
	uint64_t announcement_ordinal;
	if (!next_output_announcement_ordinal(server, &announcement_ordinal)) {
		wlr_log(WLR_ERROR, "%s", "output announcement ordinal exhausted");
		free(output);
		return;
	}
	if (!wtwm_output_identity_init(&output->identity, wlr_output->name,
			wlr_output->make, wlr_output->model, wlr_output->serial,
			announcement_ordinal)) {
		wlr_log(WLR_ERROR, "%s", "unable to copy output identity");
		free(output);
		return;
	}
	if (!wlr_output_init_render(wlr_output, server->allocator,
			server->renderer)) {
		wlr_log(WLR_ERROR, "%s", "unable to initialize output rendering");
		wtwm_output_identity_finish(&output->identity);
		free(output);
		return;
	}
	struct wlr_output_state state;
	wlr_output_state_init(&state);
	wlr_output_state_set_enabled(&state, true);
	struct wlr_output_mode *mode = wlr_output_preferred_mode(wlr_output);
	if (mode != NULL) wlr_output_state_set_mode(&state, mode);
	bool committed = wlr_output_commit_state(wlr_output, &state);
	wlr_output_state_finish(&state);
	if (!committed) {
		wlr_log(WLR_ERROR, "%s", "unable to enable announced output");
		wtwm_output_identity_finish(&output->identity);
		free(output);
		return;
	}
	output->server = server;
	output->wlr = wlr_output;
	output->scene_output = wlr_scene_output_create(server->scene, wlr_output);
	if (output->scene_output == NULL) {
		wlr_log(WLR_ERROR, "%s", "unable to create output scene");
		struct wlr_output_state disable;
		wlr_output_state_init(&disable);
		wlr_output_state_set_enabled(&disable, false);
		(void)wlr_output_commit_state(wlr_output, &disable);
		wlr_output_state_finish(&disable);
		wtwm_output_identity_finish(&output->identity);
		free(output);
		return;
	}
	output->scene_output_destroy.notify = output_scene_output_destroy;
	wl_signal_add(&output->scene_output->events.destroy,
		&output->scene_output_destroy);
	output->frame.notify = output_frame;
	wl_signal_add(&wlr_output->events.frame, &output->frame);
	output->request_state.notify = output_request_state;
	wl_signal_add(&wlr_output->events.request_state, &output->request_state);
	output->destroy.notify = output_destroy;
	wl_signal_add(&wlr_output->events.destroy, &output->destroy);
	wl_list_insert(&server->outputs, &output->link);
	bool restoration_prepared = begin_output_topology_mutation(server);
	if (!restoration_prepared || !attach_output_layout(output)) {
		wlr_log(WLR_ERROR, "%s", "unable to add announced output to layout");
		wl_list_remove(&output->frame.link);
		wl_list_remove(&output->request_state.link);
		wl_list_remove(&output->destroy.link);
		wl_list_remove(&output->link);
		wlr_scene_output_destroy(output->scene_output);
		struct wlr_output_state disable;
		wlr_output_state_init(&disable);
		wlr_output_state_set_enabled(&disable, false);
		(void)wlr_output_commit_state(wlr_output, &disable);
		wlr_output_state_finish(&disable);
		wtwm_output_identity_finish(&output->identity);
		free(output);
		server->topology_refresh_pending = false;
		finish_output_topology_mutation(server, false);
		return;
	}
	struct wlr_box box = {0};
	wlr_output_layout_get_box(server->output_layout, wlr_output, &box);
	float background[4];
	configured_color(server, "DefaultBackground", "white", NULL, background);
	output->background = wlr_scene_rect_create(&server->scene->tree,
		box.width, box.height, background);
	if (output->background == NULL) {
		wlr_log(WLR_ERROR, "%s", "unable to create output root background");
		detach_output_layout(output);
		wl_list_remove(&output->frame.link);
		wl_list_remove(&output->request_state.link);
		wl_list_remove(&output->destroy.link);
		wl_list_remove(&output->link);
		wlr_scene_output_destroy(output->scene_output);
		struct wlr_output_state disable;
		wlr_output_state_init(&disable);
		wlr_output_state_set_enabled(&disable, false);
		(void)wlr_output_commit_state(wlr_output, &disable);
		wlr_output_state_finish(&disable);
		wtwm_output_identity_finish(&output->identity);
		free(output);
		server->topology_refresh_pending = false;
		finish_output_topology_mutation(server, false);
		return;
	}
	wlr_scene_node_set_position(&output->background->node, box.x, box.y);
	wlr_scene_node_lower_to_bottom(&output->background->node);
	output->background_destroy.notify = output_background_destroy;
	wl_signal_add(&output->background->node.events.destroy,
		&output->background_destroy);
	finish_output_topology_mutation(server, true);
}

static void update_toplevel_metadata(struct toplevel *toplevel,
	bool title_changed);

static void server_max_window_size(struct server *server,
		const struct wtwm_placement_area *area, int *width, int *height) {
	if (server->config.max_window_size_set) {
		*width = server->config.max_window_width;
		*height = server->config.max_window_height;
	} else {
		wtwm_default_max_window_size(area->width, area->height, width, height);
	}
}

static void clip_initial_toplevel_size(struct toplevel *toplevel,
		const struct wtwm_placement_area *area, int *width, int *height) {
	int max_width = 0, max_height = 0;
	server_max_window_size(toplevel->server, area, &max_width, &max_height);
	wtwm_clip_initial_size(max_width, max_height, width, height);
}

static bool take_session_record(struct toplevel *toplevel,
		struct wtwm_session_record *record) {
	memset(record, 0, sizeof(*record));
	if (!toplevel->server->config.restart_previous_state) return false;
	struct wtwm_session_identity identity = session_identity(toplevel);
	enum wtwm_session_match_result match = wtwm_session_state_take_unique(
		&toplevel->server->session_state, &identity, record);
	if (match == WTWM_SESSION_MATCH_AMBIGUOUS) {
		wlr_log(WLR_ERROR,
			"RestartPreviousState skipped ambiguous identity for '%s'",
			toplevel_title(toplevel));
	}
	return match == WTWM_SESSION_MATCH_UNIQUE;
}

static void apply_session_geometry(struct toplevel *toplevel,
		const struct wtwm_session_record *record) {
	struct wtwm_placement_area area;
	if (!output_area_for_outer(toplevel->server, record->geometry.x,
			record->geometry.y, record->geometry.width, record->geometry.height,
			&area)) return;
	int width = record->geometry.width;
	int height = record->geometry.height;
	if (width < 1 || height < 1) return;
	constrain_toplevel_size(toplevel, &width, &height);
	clip_initial_toplevel_size(toplevel, &area, &width, &height);
	toplevel->width = width;
	toplevel->height = height;
	struct wtwm_frame_geometry geometry;
	toplevel_geometry(toplevel, &geometry);
	int frame_x = record->geometry.x;
	int frame_y = record->geometry.y;
	wtwm_clamp_outer_position(&area, geometry.outer_width,
		geometry.outer_height, &frame_x, &frame_y);
	if (toplevel->xwayland != NULL) {
		configure_xwayland_frame(toplevel, frame_x, frame_y, width, height);
	} else {
		wlr_xdg_toplevel_set_size(toplevel->xdg, width, height);
		wlr_scene_node_set_position(&toplevel->tree->node, frame_x, frame_y);
		sync_toplevel_popups(toplevel);
		toplevel->frame_x = frame_x;
		toplevel->frame_y = frame_y;
		toplevel->frame_positioned = true;
	}
	toplevel->placed = true;
	toplevel->placement_kind = WTWM_PLACEMENT_REMAPPED;
}

static void apply_session_policy(struct toplevel *toplevel,
		const struct wtwm_session_record *record) {
	toplevel->auto_raise = record->auto_raise;
	if (record->has_manual_icon_position) {
		toplevel->icon_x = record->icon_x;
		toplevel->icon_y = record->icon_y;
		toplevel->icon_moved = true;
	}
	toplevel->zoom.mode = action_zoom_mode(record->zoom_mode);
	if (toplevel->zoom.mode != WTWM_ACTION_NOP) {
		struct wtwm_placement_area area;
		if (!output_area_for_outer(toplevel->server,
				record->zoom_saved_geometry.x, record->zoom_saved_geometry.y,
				record->zoom_saved_geometry.width,
				record->zoom_saved_geometry.height, &area)) {
			toplevel->zoom.mode = WTWM_ACTION_NOP;
			goto session_policy_complete;
		}
		int width = record->zoom_saved_geometry.width;
		int height = record->zoom_saved_geometry.height;
		constrain_toplevel_size(toplevel, &width, &height);
		clip_initial_toplevel_size(toplevel, &area, &width, &height);
		struct wtwm_frame_geometry geometry;
		wtwm_frame_geometry(width, height, toplevel->border_width,
			toplevel->title_bar_height, toplevel->decorated, &geometry);
		int x = record->zoom_saved_geometry.x;
		int y = record->zoom_saved_geometry.y;
		wtwm_clamp_outer_position(&area, geometry.outer_width,
			geometry.outer_height, &x, &y);
		toplevel->zoom.saved = (struct wtwm_interaction_box){
			.x = x,
			.y = y,
			.width = width,
			.height = height,
		};
	}
session_policy_complete:
	toplevel->session_restored = true;
	toplevel->session_focus = record->focused;
	toplevel->session_stack_rank = record->stack_rank;
}

static void restore_session_stack_and_focus(struct server *server) {
	size_t restored_count = 0;
	struct toplevel *toplevel;
	wl_list_for_each(toplevel, &server->toplevels, link) {
		toplevel->session_stack_applied = false;
		if (toplevel->session_restored) ++restored_count;
	}
	for (size_t i = 0; i < restored_count; ++i) {
		struct toplevel *selected = NULL;
		wl_list_for_each(toplevel, &server->toplevels, link) {
			if (!toplevel->session_restored ||
					toplevel->session_stack_applied) continue;
			if (selected == NULL || toplevel->session_stack_rank >
					selected->session_stack_rank) selected = toplevel;
		}
		if (selected == NULL) break;
		wl_list_remove(&selected->link);
		wl_list_insert(&server->toplevels, &selected->link);
		selected->session_stack_applied = true;
	}
	wl_list_for_each(toplevel, &server->toplevels, link)
		sync_toplevel_scene_stack(toplevel);

	if (server->session_state.focus_root) {
		server->focus_root = true;
		clear_keyboard_focus(server);
		return;
	}
	wl_list_for_each(toplevel, &server->toplevels, link) {
		if (!toplevel->session_restored || !toplevel->session_focus ||
				toplevel->iconified) continue;
		server->focus_root = false;
		focus_toplevel(toplevel, true, false, "session-restore");
		return;
	}
}

static bool place_native_toplevel(struct toplevel *toplevel) {
	struct wtwm_placement_area area;
	struct toplevel *parent = toplevel->xdg->parent != NULL ?
		toplevel_from_xdg(toplevel->xdg->parent) : NULL;
	bool selected = toplevel->placed ?
		output_area_for_toplevel(toplevel, false, &area) :
		(parent != NULL && parent != toplevel && parent->mapped ?
			output_area_for_toplevel(parent, false, &area) :
			output_area_for_point(toplevel->server,
				(int)toplevel->server->cursor->x,
				(int)toplevel->server->cursor->y, &area));
	if (!selected) return false;
	toplevel->placement_area = area;
	int width = toplevel->width, height = toplevel->height;
	clip_initial_toplevel_size(toplevel, &area, &width, &height);
	if (width != toplevel->width || height != toplevel->height) {
		toplevel->width = width;
		toplevel->height = height;
		wlr_xdg_toplevel_set_size(toplevel->xdg, width, height);
	}
	if (toplevel->placed) {
		toplevel->placement_kind = WTWM_PLACEMENT_REMAPPED;
		return true;
	}
	int pointer_x = (int)toplevel->server->cursor->x;
	int pointer_y = (int)toplevel->server->cursor->y;
	if (parent != NULL && parent != toplevel && parent->mapped)
		output_local_pointer(toplevel->server, &area, &pointer_x, &pointer_y);
	int x = pointer_x, y = pointer_y;
	if (toplevel->server->config.random_placement) {
		wtwm_random_placement_next(&toplevel->server->random_placement,
			area.width, area.height, width, height, &x, &y);
		x += area.x;
		y += area.y;
		toplevel->placement_kind = WTWM_PLACEMENT_RANDOM;
	} else {
		wtwm_pointer_placement(toplevel->server->placement_index,
			pointer_x, pointer_y, &x, &y);
		toplevel->placement_kind = WTWM_PLACEMENT_POINTER;
	}
	struct wtwm_frame_geometry geometry;
	toplevel_geometry(toplevel, &geometry);
	if (toplevel->placement_kind == WTWM_PLACEMENT_POINTER &&
			toplevel->server->config.dont_move_off)
		wtwm_clamp_outer_position(&area, geometry.outer_width,
			geometry.outer_height, &x, &y);
	wlr_scene_node_set_position(&toplevel->tree->node, x, y);
	toplevel->frame_x = x;
	toplevel->frame_y = y;
	toplevel->placed = true;
	++toplevel->server->placement_index;
	return true;
}

static void complete_native_map(struct toplevel *toplevel) {
	if (!place_native_toplevel(toplevel)) {
		toplevel->placement_pending = true;
		toplevel->placement_waiting_output = true;
		if (toplevel->placement_order == 0)
			toplevel->placement_order =
				++toplevel->server->placement_order_next;
		wlr_scene_node_set_enabled(&toplevel->tree->node, false);
		return;
	}
	toplevel->placement_pending = false;
	toplevel->placement_waiting_output = false;
	struct wtwm_session_record session_record;
	bool restored = take_session_record(toplevel, &session_record);
	if (restored) {
		apply_session_geometry(toplevel, &session_record);
		apply_session_policy(toplevel, &session_record);
	}
	wlr_scene_node_set_enabled(&toplevel->tree->node, true);
	test_trace_toplevel_event(toplevel, "map", "client");
	if (restored ? session_record.iconified :
			should_start_iconified(toplevel, toplevel->placement_initial_rules)) {
		set_toplevel_iconified(toplevel, true);
	} else {
		suspend_toplevel(toplevel, false);
		process_cursor_motion(toplevel->server,
			toplevel->server->current_input_time_ms);
	}
	if (restored) {
		restore_session_stack_and_focus(toplevel->server);
		wtwm_session_record_finish(&session_record);
	}
}

static void toplevel_map(struct wl_listener *listener, void *data) {
	(void)data;
	struct toplevel *toplevel = wl_container_of(listener, toplevel, map);
	if (toplevel->mapped) return;
	(void)normalize_xdg_surface_geometry(toplevel, "xdg_map");
	int previous_width = toplevel->width;
	int previous_height = toplevel->height;
	struct wlr_box geometry;
	wtwm_xdg_surface_get_geometry(toplevel->xdg->base, &geometry);
	(void)sanitize_toplevel_client_size(toplevel, "xdg_map",
		geometry.width, geometry.height, &toplevel->width, &toplevel->height);
	update_decoration(toplevel);
	if (toplevel->width != previous_width || toplevel->height != previous_height)
		test_trace_toplevel_event(toplevel, "configure", "client");
	toplevel->placement_initial_rules = initialize_toplevel_rules(toplevel);
	toplevel->mapped = true;
	toplevel->iconified = false;
	wl_list_insert(&toplevel->server->toplevels, &toplevel->link);
	sync_toplevel_scene_stack(toplevel);
	sync_icon_manager_toplevel(toplevel);
	complete_native_map(toplevel);
}

static void dismiss_toplevel_popups(struct toplevel *toplevel) {
	for (;;) {
		struct popup *popup, *deepest = NULL;
		wl_list_for_each(popup, &toplevel->server->popups, link) {
			if (popup->root == toplevel &&
				(deepest == NULL || popup->depth > deepest->depth))
				deepest = popup;
		}
		if (deepest == NULL) return;
		wlr_xdg_popup_destroy(deepest->xdg);
	}
}

static void unmanage_toplevel(struct toplevel *toplevel) {
	struct server *server = toplevel->server;
	bool placement_pending = toplevel->placement_pending;
	bool had_logical_focus = server->focus == toplevel;
	bool had_keyboard_focus = surface_belongs_to_toplevel(
		server->seat->keyboard_state.focused_surface, toplevel);
	bool had_pointer_focus = surface_belongs_to_toplevel(
		server->seat->pointer_state.focused_surface, toplevel);
	if (placement_pending) {
		if (toplevel == server->grabbed) cancel_initial_placement(toplevel);
		else {
			toplevel->placement_pending = false;
			toplevel->placement_waiting_output = false;
			test_trace_toplevel_event_at(toplevel, "abort", "placement",
				toplevel->frame_x, toplevel->frame_y,
				toplevel->width, toplevel->height);
		}
	} else if (toplevel == server->grabbed) {
		reset_cursor(server);
	}
	if (server->continuation.toplevel == toplevel)
		memset(&server->continuation, 0, sizeof(server->continuation));
	if (server->menu.target == toplevel ||
			server->menu.definition == &server->windows_menu) hide_menu(server);
	if (server->ring_leader == toplevel) server->ring_leader = NULL;
	if (server->pointer_toplevel == toplevel) {
		server->pointer_toplevel = NULL;
		server->pointer_context = 0;
	}
	if (had_pointer_focus) wlr_seat_pointer_clear_focus(server->seat);
	dismiss_toplevel_popups(toplevel);
	if (!toplevel->mapped) return;
	remove_icon_manager_toplevel(toplevel);
	if (toplevel->icon_region_allocated && server->icon_layout != NULL) {
		(void)wtwm_icon_layout_release(server->icon_layout,
			toplevel->icon_identity);
		toplevel->icon_region_allocated = false;
	}
	toplevel->mapped = false;
	wl_list_remove(&toplevel->link);
	wl_list_init(&toplevel->link);
	wlr_scene_node_set_enabled(&toplevel->tree->node, false);
	if (toplevel->icon_tree != NULL)
		wlr_scene_node_set_enabled(&toplevel->icon_tree->node, false);
	if (!placement_pending) test_trace_toplevel_event(toplevel, "unmap", "client");
	if (had_keyboard_focus || had_logical_focus) {
		server->focus_root = true;
		clear_keyboard_focus(server);
	}
}

static void toplevel_unmap(struct wl_listener *listener, void *data) {
	(void)data;
	struct toplevel *toplevel = wl_container_of(listener, toplevel, unmap);
	unmanage_toplevel(toplevel);
}

static void toplevel_commit(struct wl_listener *listener, void *data) {
	(void)data;
	struct toplevel *toplevel = wl_container_of(listener, toplevel, commit);
	(void)normalize_xdg_surface_geometry(toplevel, "xdg_commit");
	int previous_width = toplevel->width;
	int previous_height = toplevel->height;
	if (toplevel->xdg->base->initial_commit) {
		wlr_xdg_toplevel_set_size(toplevel->xdg, 0, 0);
		update_toplevel_metadata(toplevel, false);
	}
	struct wlr_box geometry;
	wtwm_xdg_surface_get_geometry(toplevel->xdg->base, &geometry);
	(void)sanitize_toplevel_client_size(toplevel, "xdg_commit",
		geometry.width, geometry.height, &toplevel->width, &toplevel->height);
	update_decoration(toplevel);
	if (toplevel->width != previous_width || toplevel->height != previous_height)
		test_trace_toplevel_event(toplevel, "configure", "client");
}

static void toplevel_destroy(struct wl_listener *listener, void *data) {
	(void)data;
	struct toplevel *toplevel = wl_container_of(listener, toplevel, destroy);
	unmanage_toplevel(toplevel);
	test_trace_toplevel_event(toplevel, "destroy", "client");
	wl_list_remove(&toplevel->map.link);
	wl_list_remove(&toplevel->unmap.link);
	wl_list_remove(&toplevel->commit.link);
	wl_list_remove(&toplevel->destroy.link);
	wl_list_remove(&toplevel->request_move.link);
	wl_list_remove(&toplevel->request_resize.link);
	wl_list_remove(&toplevel->request_show_window_menu.link);
	wl_list_remove(&toplevel->request_maximize.link);
	wl_list_remove(&toplevel->request_fullscreen.link);
	wl_list_remove(&toplevel->request_minimize.link);
	wl_list_remove(&toplevel->set_title.link);
	wl_list_remove(&toplevel->set_app_id.link);
	if (toplevel->xdg->base->data == toplevel->content)
		toplevel->xdg->base->data = NULL;
	wlr_scene_node_destroy(&toplevel->tree->node);
	destroy_icon_scene(toplevel);
	clear_icon_manager_render_cache(toplevel);
	free(toplevel->title_buttons);
	free(toplevel->net_wm_icon_pixels);
	free(toplevel->wm_hints_icon_bits);
	free(toplevel);
}

static bool validate_xdg_pointer_request(struct toplevel *toplevel,
		struct wlr_seat_client *seat_client, uint32_t serial,
		const char *action) {
	struct server *server = toplevel->server;
	bool seat_matches = seat_client != NULL && seat_client->seat == server->seat;
	bool client_matches = seat_matches && toplevel->xdg->base->client != NULL &&
		seat_client->client == toplevel->xdg->base->client->client;
	struct wlr_surface *pointer_surface =
		server->seat->pointer_state.focused_surface;
	bool pointer_surface_matches = client_matches &&
		server->seat->pointer_state.focused_client == seat_client &&
		pointer_surface != NULL &&
		wlr_surface_get_root_surface(pointer_surface) ==
			toplevel->xdg->base->surface;
	/* A grab may have started on a subsurface.  Validate the root explicitly,
	 * then let wlroots enforce the one-button/contact and exact-serial rules. */
	bool pointer_valid = pointer_surface_matches &&
		server->seat->pointer_state.grab_serial == serial &&
		wlr_seat_validate_pointer_grab_serial(server->seat, NULL, serial);
	struct wlr_touch_point *touch_point = NULL;
	bool touch_valid = client_matches && !pointer_valid &&
		server->seat->touch_state.grab_serial == serial &&
		wlr_seat_validate_touch_grab_serial(server->seat, NULL, serial,
			&touch_point) && touch_point != NULL &&
		touch_point->client == seat_client && touch_point->surface != NULL &&
		wlr_surface_get_root_surface(touch_point->surface) ==
			toplevel->xdg->base->surface;
	bool serial_valid = pointer_valid || touch_valid;
	if (!serial_valid) {
		wlr_log(WLR_DEBUG,
			"event=client_request protocol=xdg_shell action=%s "
			"outcome=rejected reason=%s serial=%" PRIu32,
			action, !seat_matches ? "seat" : (!client_matches ? "client" :
			"surface_or_grab"), serial);
	}
	return serial_valid;
}

static void request_move(struct wl_listener *listener, void *data) {
	struct toplevel *toplevel = wl_container_of(listener, toplevel, request_move);
	struct wlr_xdg_toplevel_move_event *event = data;
	if (event == NULL || event->toplevel != toplevel->xdg ||
			!validate_xdg_pointer_request(toplevel,
				event->seat, event->serial, "move")) return;
	begin_interactive(toplevel, CURSOR_MOVE, 0, false, false,
		toplevel->server->current_input_time_ms);
}

static void request_resize(struct wl_listener *listener, void *data) {
	struct toplevel *toplevel = wl_container_of(listener, toplevel, request_resize);
	struct wlr_xdg_toplevel_resize_event *event = data;
	if (event == NULL || event->toplevel != toplevel->xdg ||
			!validate_xdg_pointer_request(toplevel,
				event->seat, event->serial, "resize")) return;
	begin_interactive(toplevel, CURSOR_RESIZE, event->edges, false, false,
		toplevel->server->current_input_time_ms);
}

static void request_show_window_menu(struct wl_listener *listener, void *data) {
	struct toplevel *toplevel =
		wl_container_of(listener, toplevel, request_show_window_menu);
	struct wlr_xdg_toplevel_show_window_menu_event *event = data;
	if (event == NULL || event->toplevel != toplevel->xdg ||
			!validate_xdg_pointer_request(toplevel,
				event->seat, event->serial, "show_window_menu")) return;
	/* twm menus are controlled by configured bindings, not the CSD protocol.
	 * The validated request is deliberately a visible no-op. */
	wlr_log(WLR_DEBUG,
		"event=client_request protocol=xdg_shell action=show_window_menu "
		"outcome=ignored reason=binding_policy serial=%" PRIu32,
		event->serial);
}

static void request_maximize(struct wl_listener *listener, void *data) {
	(void)data;
	struct toplevel *toplevel = wl_container_of(listener, toplevel, request_maximize);
	if (toplevel->xdg->base->initialized) wlr_xdg_surface_schedule_configure(toplevel->xdg->base);
}

static void request_fullscreen(struct wl_listener *listener, void *data) {
	(void)data;
	struct toplevel *toplevel = wl_container_of(listener, toplevel, request_fullscreen);
	if (toplevel->xdg->base->initialized) wlr_xdg_surface_schedule_configure(toplevel->xdg->base);
}

static void request_minimize(struct wl_listener *listener, void *data) {
	(void)data;
	struct toplevel *toplevel = wl_container_of(listener, toplevel, request_minimize);
	struct wtwm_action action = {.type = WTWM_ACTION_ICONIFY};
	execute_action(toplevel->server, toplevel, &action, WTWM_CONTEXT_WINDOW);
}

static void update_toplevel_metadata(struct toplevel *toplevel, bool title_changed) {
	if (title_changed) update_title_text(toplevel);
	bool was_decorated = toplevel->decorated;
	set_decorated(toplevel, should_decorate(toplevel));
	if (toplevel->xwayland != NULL && toplevel->associated && toplevel->mapped &&
			was_decorated != toplevel->decorated)
		configure_xwayland_client(toplevel, toplevel->xwayland->x,
			toplevel->xwayland->y, toplevel->xwayland->width,
			toplevel->xwayland->height);
	if (toplevel->mapped) sync_icon_manager_toplevel(toplevel);
	if (title_changed) refresh_toplevel_icon(toplevel);
	if (title_changed) test_trace_toplevel_event(toplevel, "title", "title");
}

static void set_title(struct wl_listener *listener, void *data) {
	(void)data;
	struct toplevel *toplevel = wl_container_of(listener, toplevel, set_title);
	update_toplevel_metadata(toplevel, true);
}

static void set_app_id(struct wl_listener *listener, void *data) {
	(void)data;
	struct toplevel *toplevel = wl_container_of(listener, toplevel, set_app_id);
	update_toplevel_metadata(toplevel, false);
}

static void new_toplevel(struct wl_listener *listener, void *data) {
	struct server *server = wl_container_of(listener, server, new_toplevel);
	struct wlr_xdg_toplevel *xdg = data;
	struct toplevel *toplevel = calloc(1, sizeof(*toplevel));
	if (toplevel == NULL) return;
	toplevel->server = server;
	toplevel->xdg = xdg;
	toplevel->icon_identity = ++server->next_icon_identity;
	test_trace_assign_id(toplevel);
	wl_list_init(&toplevel->link);
	toplevel->width = 640;
	toplevel->height = 480;
	toplevel->border_width = configured_border_width(server);
	toplevel->title_bar_height = configured_title_bar_height(server);
	toplevel->tree = wlr_scene_tree_create(server->view_tree);
	if (toplevel->tree == NULL) {
		free(toplevel);
		wlr_xdg_toplevel_send_close(xdg);
		return;
	}
	wlr_scene_node_set_enabled(&toplevel->tree->node, false);
	toplevel->tree->node.data = toplevel;
	float border[4];
	configured_color(server, "BorderColor", "black", toplevel, border);
	toplevel->frame = wlr_scene_rect_create(toplevel->tree, 1, 1, border);
	toplevel->frame_pattern = wlr_scene_buffer_create(toplevel->tree, NULL);
	if (toplevel->frame == NULL || toplevel->frame_pattern == NULL ||
			!create_title_scene(toplevel)) {
		wlr_scene_node_destroy(&toplevel->tree->node);
		free(toplevel->title_buttons);
		free(toplevel);
		wlr_xdg_toplevel_send_close(xdg);
		return;
	}
	toplevel->map.notify = toplevel_map;
	wl_signal_add(&xdg->base->surface->events.map, &toplevel->map);
	toplevel->commit.notify = toplevel_commit;
	wl_signal_add(&xdg->base->surface->events.commit, &toplevel->commit);
	toplevel->content = wlr_scene_xdg_surface_create(toplevel->tree, xdg->base);
	xdg->base->data = toplevel->content;
	update_toplevel_metadata(toplevel, true);
	toplevel->unmap.notify = toplevel_unmap;
	wl_signal_add(&xdg->base->surface->events.unmap, &toplevel->unmap);
	toplevel->destroy.notify = toplevel_destroy;
	wl_signal_add(&xdg->events.destroy, &toplevel->destroy);
	toplevel->request_move.notify = request_move;
	wl_signal_add(&xdg->events.request_move, &toplevel->request_move);
	toplevel->request_resize.notify = request_resize;
	wl_signal_add(&xdg->events.request_resize, &toplevel->request_resize);
	toplevel->request_show_window_menu.notify = request_show_window_menu;
	wl_signal_add(&xdg->events.request_show_window_menu,
		&toplevel->request_show_window_menu);
	toplevel->request_maximize.notify = request_maximize;
	wl_signal_add(&xdg->events.request_maximize, &toplevel->request_maximize);
	toplevel->request_fullscreen.notify = request_fullscreen;
	wl_signal_add(&xdg->events.request_fullscreen, &toplevel->request_fullscreen);
	toplevel->request_minimize.notify = request_minimize;
	wl_signal_add(&xdg->events.request_minimize, &toplevel->request_minimize);
	toplevel->set_title.notify = set_title;
	wl_signal_add(&xdg->events.set_title, &toplevel->set_title);
	toplevel->set_app_id.notify = set_app_id;
	wl_signal_add(&xdg->events.set_app_id, &toplevel->set_app_id);
}

static void destroy_xwayland_scene(struct toplevel *toplevel);

static bool create_xwayland_frame_scene(struct toplevel *toplevel) {
	if (toplevel->tree != NULL) return true;
	struct wlr_scene_tree *parent = toplevel->xwayland->override_redirect ?
		toplevel->server->overlay_tree : toplevel->server->view_tree;
	toplevel->tree = wlr_scene_tree_create(parent);
	if (toplevel->tree == NULL) return false;
	wlr_scene_node_set_enabled(&toplevel->tree->node, false);
	toplevel->tree->node.data = toplevel;
	float border[4];
	configured_color(toplevel->server, "BorderColor", "black", toplevel, border);
	toplevel->frame = wlr_scene_rect_create(toplevel->tree, 1, 1, border);
	toplevel->frame_pattern = wlr_scene_buffer_create(toplevel->tree, NULL);
	if (toplevel->frame == NULL || toplevel->frame_pattern == NULL ||
			!create_title_scene(toplevel)) {
		wlr_scene_node_destroy(&toplevel->tree->node);
		toplevel->tree = NULL;
		free(toplevel->title_buttons);
		toplevel->title_buttons = NULL;
		toplevel->title_button_count = 0;
		return false;
	}
	update_toplevel_metadata(toplevel, true);
	return true;
}

static bool create_xwayland_scene(struct toplevel *toplevel) {
	bool created_frame = toplevel->tree == NULL;
	if (!create_xwayland_frame_scene(toplevel)) return false;
	if (toplevel->content != NULL) return true;
	if (toplevel->xwayland->surface == NULL) return true;
	toplevel->content = wlr_scene_subsurface_tree_create(
		toplevel->tree, toplevel->xwayland->surface);
	if (toplevel->content == NULL) {
		if (created_frame) destroy_xwayland_scene(toplevel);
		return false;
	}
	update_toplevel_metadata(toplevel, true);
	return true;
}

static void destroy_xwayland_scene(struct toplevel *toplevel) {
	if (toplevel->tree != NULL) wlr_scene_node_destroy(&toplevel->tree->node);
	destroy_icon_scene(toplevel);
	free(toplevel->title_buttons);
	toplevel->title_buttons = NULL;
	toplevel->title_button_count = 0;
	toplevel->tree = NULL;
	toplevel->content = NULL;
	toplevel->frame = NULL;
	toplevel->frame_pattern = NULL;
	toplevel->title_tree = NULL;
	toplevel->title = NULL;
	toplevel->focus_mark = NULL;
	toplevel->title_text = NULL;
}

static void position_xwayland_transient(struct toplevel *toplevel) {
	if (toplevel->xwayland->override_redirect || toplevel->tree == NULL) return;
	struct wlr_xwayland_surface *parent_surface = toplevel->xwayland->parent;
	struct toplevel *parent = parent_surface != NULL ? parent_surface->data : NULL;
	if (parent == NULL || parent == toplevel || !parent->mapped || parent->tree == NULL ||
			parent_surface->override_redirect) return;
	/* twm initially stacks a transient immediately above its parent.  Keep the
	 * compositor's top-to-bottom model in the same order as the X server; later
	 * explicit raise/lower operations still affect one window at a time. */
	if (toplevel->mapped && toplevel->link.next != &parent->link) {
		wl_list_remove(&toplevel->link);
		wl_list_insert(parent->link.prev, &toplevel->link);
	}
	wlr_scene_node_place_above(&toplevel->tree->node, &parent->tree->node);
	wlr_xwayland_surface_restack(toplevel->xwayland,
		parent_surface, XCB_STACK_MODE_ABOVE);
	test_trace_toplevel_event(toplevel, "restack", "frame");
}

static void position_xwayland_transient_children(struct toplevel *parent) {
	struct toplevel *child;
	wl_list_for_each(child, &parent->server->xwayland_views, xwayland_link) {
		if (child != parent && child->mapped && child->associated &&
				child->xwayland->parent == parent->xwayland)
			position_xwayland_transient(child);
	}
}

static bool xwayland_position_flag(const struct toplevel *toplevel,
		uint32_t flag) {
	return toplevel->xwayland->size_hints != NULL &&
		(toplevel->xwayland->size_hints->flags & flag) != 0;
}

static bool xwayland_initial_area(struct toplevel *toplevel, int width,
		int height, struct wtwm_placement_area *area, struct output **output) {
	bool transient = toplevel->xwayland->parent != NULL;
	bool ask_user = wtwm_placement_asks_user(transient,
		xwayland_position_flag(toplevel, XCB_ICCCM_SIZE_HINT_US_POSITION),
		xwayland_position_flag(toplevel, XCB_ICCCM_SIZE_HINT_P_POSITION),
		toplevel->server->config.use_p_position_mode,
		toplevel->xwayland->x, toplevel->xwayland->y);
	if (ask_user)
		return output_selection_for_point(toplevel->server,
			(int)toplevel->server->cursor->x,
			(int)toplevel->server->cursor->y, area, output);
	struct wlr_xwayland_surface *parent_surface = toplevel->xwayland->parent;
	struct toplevel *parent = parent_surface != NULL ? parent_surface->data : NULL;
	if (parent != NULL && parent != toplevel && parent->mapped &&
			!parent_surface->override_redirect)
		return output_selection_for_toplevel(parent, false, area, output);
	int saved_width = toplevel->width;
	int saved_height = toplevel->height;
	toplevel->width = width;
	toplevel->height = height;
	struct wtwm_frame_geometry geometry;
	toplevel_geometry(toplevel, &geometry);
	toplevel->width = saved_width;
	toplevel->height = saved_height;
	int gravity_x = -1, gravity_y = -1;
	xwayland_gravity_offsets(toplevel, &gravity_x, &gravity_y);
	struct wtwm_window_position position;
	wtwm_initial_window_position(toplevel->xwayland->x, toplevel->xwayland->y,
		toplevel->original_client_border, &geometry,
		toplevel->server->config.client_border_width,
		gravity_x, gravity_y, &position);
	return output_selection_for_point(toplevel->server, position.frame_x,
		position.frame_y, area, output);
}

static bool initial_xwayland_frame(struct toplevel *toplevel,
		const struct wtwm_placement_area *area, int width, int height,
		bool start_iconified, int *frame_x, int *frame_y) {
	bool transient = toplevel->xwayland->parent != NULL;
	bool ask_user = wtwm_placement_asks_user(transient,
		xwayland_position_flag(toplevel, XCB_ICCCM_SIZE_HINT_US_POSITION),
		xwayland_position_flag(toplevel, XCB_ICCCM_SIZE_HINT_P_POSITION),
		toplevel->server->config.use_p_position_mode,
		toplevel->xwayland->x, toplevel->xwayland->y);
	int requested_x = toplevel->xwayland->x;
	int requested_y = toplevel->xwayland->y;
	if (ask_user && toplevel->server->config.random_placement) {
		wtwm_random_placement_next(&toplevel->server->random_placement,
			area->width, area->height, width, height,
			&requested_x, &requested_y);
		requested_x += area->x;
		requested_y += area->y;
		toplevel->placement_kind = WTWM_PLACEMENT_RANDOM;
	} else if (ask_user && !start_iconified) {
		struct wtwm_frame_geometry geometry;
		toplevel_geometry(toplevel, &geometry);
		wtwm_placement_prompt_position(area,
			toplevel->server->config.dont_move_off,
			geometry.outer_width, geometry.outer_height,
			(int)toplevel->server->cursor->x,
			(int)toplevel->server->cursor->y, frame_x, frame_y);
		toplevel->placement_kind = WTWM_PLACEMENT_INTERACTIVE;
		return true;
	} else {
		toplevel->placement_kind = WTWM_PLACEMENT_REQUESTED;
	}
	struct wtwm_frame_geometry geometry;
	toplevel_geometry(toplevel, &geometry);
	int gravity_x = -1, gravity_y = -1;
	xwayland_gravity_offsets(toplevel, &gravity_x, &gravity_y);
	struct wtwm_window_position position;
	wtwm_initial_window_position(requested_x, requested_y,
		toplevel->original_client_border, &geometry,
		toplevel->server->config.client_border_width,
		gravity_x, gravity_y, &position);
	*frame_x = position.frame_x;
	*frame_y = position.frame_y;
	if (ask_user && toplevel->server->config.random_placement)
		++toplevel->server->placement_index;
	return false;
}

static void expose_managed_xwayland(struct toplevel *toplevel,
		bool start_iconified) {
	update_decoration(toplevel);
	wlr_scene_node_set_enabled(&toplevel->tree->node, true);
	sync_icon_manager_toplevel(toplevel);
	test_trace_toplevel_event(toplevel, "map", "client");
	position_xwayland_transient(toplevel);
	position_xwayland_transient_children(toplevel);
	if (start_iconified) {
		set_toplevel_iconified(toplevel, true);
	} else {
		suspend_toplevel(toplevel, false);
		process_cursor_motion(toplevel->server,
			toplevel->server->current_input_time_ms);
	}
}

static void start_next_initial_placement(struct server *server) {
	if (server->grabbed != NULL || server->input.pointer_count == 0) return;
	struct toplevel *candidate = NULL, *item;
	wl_list_for_each(item, &server->toplevels, link) {
		if (!item->placement_pending || item->placement_waiting_output) continue;
		if (candidate == NULL || item->placement_order < candidate->placement_order)
			candidate = item;
	}
	if (candidate == NULL) return;
	struct wtwm_frame_geometry geometry;
	toplevel_geometry(candidate, &geometry);
	int x = 0, y = 0;
	wtwm_placement_prompt_position(&candidate->placement_area,
		server->config.dont_move_off,
		geometry.outer_width, geometry.outer_height,
		(int)server->cursor->x, (int)server->cursor->y, &x, &y);
	server->grabbed = candidate;
	server->cursor_mode = CURSOR_MOVE;
	server->last_interaction_moved = false;
	server->interaction = (struct interaction_session){
		.original = {.x = x, .y = y,
			.width = candidate->width, .height = candidate->height},
		.preview = {.x = x, .y = y,
			.width = candidate->width, .height = candidate->height},
		.pointer_start_x = server->cursor->x,
		.pointer_start_y = server->cursor->y,
		.started = true,
		.intent = INTERACTION_INITIAL_POSITION,
		.output_area_valid = true,
		.output_area = candidate->placement_area,
		.output = candidate->placement_output,
	};
	set_cursor_role(server, "Move");
	candidate->frame_x = x;
	candidate->frame_y = y;
	test_trace_toplevel_event_at(candidate, "begin", "placement",
		x, y, candidate->width, candidate->height);
	show_interaction_outline(server);
}

static void finish_initial_placement(struct server *server) {
	struct toplevel *toplevel = server->grabbed;
	if (toplevel == NULL || !toplevel->placement_pending) return;
	struct wtwm_interaction_box preview = server->interaction.preview;
	clear_interaction_outline(server);
	toplevel->width = preview.width;
	toplevel->height = preview.height;
	configure_xwayland_frame(toplevel, preview.x, preview.y,
		preview.width, preview.height);
	toplevel->placed = true;
	if (toplevel->placement_kind == WTWM_PLACEMENT_INTERACTIVE)
		++toplevel->server->placement_index;
	test_trace_toplevel_event_at(toplevel, "commit", "placement",
		preview.x, preview.y, preview.width, preview.height);
	toplevel->placement_pending = false;
	toplevel->placement_waiting_output = false;
	toplevel->placement_output = NULL;
	bool start_iconified = toplevel->placement_start_iconified;
	toplevel->placement_start_iconified = false;
	reset_cursor(server);
	expose_managed_xwayland(toplevel, start_iconified);
	start_next_initial_placement(server);
}

static void cancel_initial_placement(struct toplevel *toplevel) {
	if (toplevel == NULL || !toplevel->placement_pending) return;
	struct server *server = toplevel->server;
	toplevel->placement_pending = false;
	toplevel->placement_waiting_output = false;
	toplevel->placement_output = NULL;
	test_trace_toplevel_event_at(toplevel, "abort", "placement",
		server->interaction.preview.x, server->interaction.preview.y,
		server->interaction.preview.width, server->interaction.preview.height);
	if (server->grabbed == toplevel) reset_cursor(server);
	start_next_initial_placement(server);
}

static void insert_xwayland_stack(struct toplevel *toplevel) {
	/* Xwayland may associate/map sibling wl_surfaces in a different order than
	 * their X windows were created.  The XWM surface list retains the initial
	 * top-to-bottom order, the reverse of QueryTree's bottom-to-top result. */
	struct toplevel *higher = NULL, *item;
	wl_list_for_each(item, &toplevel->server->xwayland_views, xwayland_link) {
		if (item == toplevel) break;
		if (item->mapped && !item->xwayland->override_redirect) higher = item;
	}
	if (higher == NULL)
		wl_list_insert(&toplevel->server->toplevels, &toplevel->link);
	else
		wl_list_insert(&higher->link, &toplevel->link);
	sync_toplevel_scene_stack(toplevel);
}

static void complete_managed_xwayland_map(struct toplevel *toplevel) {
	struct wtwm_placement_area area;
	struct output *placement_output = NULL;
	if (!xwayland_initial_area(toplevel, toplevel->width, toplevel->height,
			&area, &placement_output)) {
		toplevel->placement_pending = true;
		toplevel->placement_waiting_output = true;
		toplevel->placement_output = NULL;
		if (toplevel->placement_order == 0)
			toplevel->placement_order =
				++toplevel->server->placement_order_next;
		wlr_scene_node_set_enabled(&toplevel->tree->node, false);
		return;
	}
	toplevel->placement_area = area;
	toplevel->placement_output = placement_output;
	toplevel->placement_pending = false;
	toplevel->placement_waiting_output = false;
	struct wtwm_session_record session_record = {0};
	bool restored = take_session_record(toplevel, &session_record);
	int width = toplevel->width, height = toplevel->height;
	clip_initial_toplevel_size(toplevel, &area, &width, &height);
	int frame_x = toplevel->frame_x;
	int frame_y = toplevel->frame_y;
	bool interactive_placement = false;
	bool start_iconified = should_start_iconified(toplevel,
		toplevel->placement_initial_rules);
	if (restored) {
		toplevel->placement_output = NULL;
		apply_session_geometry(toplevel, &session_record);
		apply_session_policy(toplevel, &session_record);
		expose_managed_xwayland(toplevel, session_record.iconified);
		restore_session_stack_and_focus(toplevel->server);
		wtwm_session_record_finish(&session_record);
		return;
	}
	if (!toplevel->frame_positioned) {
		/* Geometry uses the clipped client size, as AddWindow does. */
		toplevel->width = width;
		toplevel->height = height;
		interactive_placement = initial_xwayland_frame(toplevel, &area,
			width, height, start_iconified, &frame_x, &frame_y);
	} else {
		toplevel->placement_kind = WTWM_PLACEMENT_REMAPPED;
	}
	if (interactive_placement) {
		toplevel->placement_pending = true;
		toplevel->placement_start_iconified = start_iconified;
		if (toplevel->placement_order == 0)
			toplevel->placement_order =
				++toplevel->server->placement_order_next;
		start_next_initial_placement(toplevel->server);
		return;
	}
	toplevel->placement_output = NULL;
	configure_xwayland_frame(toplevel, frame_x, frame_y, width, height);
	toplevel->placed = true;
	expose_managed_xwayland(toplevel, start_iconified);
}

static void map_xwayland_toplevel(struct toplevel *toplevel) {
	if (toplevel->tree == NULL ||
			(toplevel->mapped && !toplevel->placement_waiting_output)) return;
	bool first_map = !toplevel->mapped;
	toplevel->xwayland_was_mapped = true;
	if (first_map)
		toplevel->placement_initial_rules = initialize_toplevel_rules(toplevel);
	toplevel->mapped = true;
	toplevel->iconified = false;
	toplevel->width = toplevel->xwayland->width;
	toplevel->height = toplevel->xwayland->height;
	if (toplevel->xwayland->override_redirect) {
		wlr_scene_node_set_position(&toplevel->tree->node,
			toplevel->xwayland->x, toplevel->xwayland->y);
		wlr_scene_node_raise_to_top(&toplevel->tree->node);
		test_trace_toplevel_event(toplevel, "raise", "frame");
	} else {
		if (first_map) insert_xwayland_stack(toplevel);
		complete_managed_xwayland_map(toplevel);
		return;
	}
	update_decoration(toplevel);
	wlr_scene_node_set_enabled(&toplevel->tree->node, true);
	test_trace_toplevel_event(toplevel, "map", "client");
	if (toplevel->xwayland->override_redirect) {
		if (wtwm_xwayland_override_redirect_wants_focus(toplevel->xwayland)) {
			struct wlr_keyboard *keyboard = wlr_seat_get_keyboard(toplevel->server->seat);
			if (toplevel->server->input.keyboard_count != 0 && keyboard != NULL) {
				wlr_seat_keyboard_notify_enter(toplevel->server->seat,
					toplevel->xwayland->surface, keyboard->keycodes,
					keyboard->num_keycodes, &keyboard->modifiers);
			}
		}
	}
}

static void resume_output_waiting_toplevels(struct server *server) {
	for (;;) {
		struct toplevel *toplevel, *oldest = NULL;
		wl_list_for_each(toplevel, &server->toplevels, link) {
			if (!toplevel->placement_waiting_output) continue;
			if (oldest == NULL ||
					toplevel->placement_order < oldest->placement_order)
				oldest = toplevel;
		}
		if (oldest == NULL) break;
		if (oldest->xdg != NULL)
			complete_native_map(oldest);
		else if (oldest->xwayland != NULL &&
				!oldest->xwayland->override_redirect)
			map_xwayland_toplevel(oldest);
		if (oldest->placement_waiting_output) break;
	}
	start_next_initial_placement(server);
}

static void xwayland_surface_map(struct wl_listener *listener, void *data) {
	(void)data;
	struct toplevel *toplevel = wl_container_of(listener, toplevel, map);
	map_xwayland_toplevel(toplevel);
	/* A bufferless StartIconified window is already logically mapped when its
	 * first Wayland buffer arrives.  Its hidden scene node will not participate
	 * in output frame delivery, so complete that first callback explicitly. */
	if (toplevel->mapped && toplevel->iconified)
		finish_surface_frame(toplevel->xwayland->surface);
}

static void xwayland_surface_unmap(struct wl_listener *listener, void *data) {
	(void)data;
	struct toplevel *toplevel = wl_container_of(listener, toplevel, unmap);
	unmanage_toplevel(toplevel);
}

static void xwayland_surface_commit(struct wl_listener *listener, void *data) {
	(void)data;
	struct toplevel *toplevel = wl_container_of(listener, toplevel, commit);
	int previous_width = toplevel->width;
	int previous_height = toplevel->height;
	(void)sanitize_toplevel_client_size(toplevel, "xwayland_commit",
		toplevel->xwayland->width, toplevel->xwayland->height,
		&toplevel->width, &toplevel->height);
	update_decoration(toplevel);
	if (toplevel->width != previous_width || toplevel->height != previous_height)
		test_trace_toplevel_event(toplevel, "configure", "client");
	/* Iconified Xwayland content is intentionally absent from output traversal.
	 * Keep completing its retained frame callbacks so rootless Xwayland can
	 * finish associating the rest of a batched X11 client set. */
	if (toplevel->iconified)
		finish_surface_frame(toplevel->xwayland->surface);
}

static void read_xwayland_icon_name(struct toplevel *toplevel) {
	xcb_connection_t *connection =
		xwayland_connection(toplevel->server);
	if (connection == NULL || toplevel->server->atom_wm_icon_name == XCB_ATOM_NONE)
		return;
	xcb_get_property_cookie_t cookie = xcb_get_property(connection, false,
		toplevel->xwayland->window_id, toplevel->server->atom_wm_icon_name,
		XCB_ATOM_ANY, 0, 2048);
	xcb_get_property_reply_t *reply = xcb_get_property_reply(connection, cookie, NULL);
	char *previous = toplevel->icon_name;
	toplevel->icon_name = NULL;
	if (reply != NULL && reply->format == 8) {
		int length = xcb_get_property_value_length(reply);
		if (length > 0)
			toplevel->icon_name = strndup(xcb_get_property_value(reply), (size_t)length);
	}
	free(reply);
	bool changed = strcmp(previous != NULL ? previous : "",
		toplevel->icon_name != NULL ? toplevel->icon_name : "") != 0;
	free(previous);
	if (changed) {
		test_trace_toplevel_event(toplevel, "icon_name", "icon");
		sync_icon_manager_toplevel(toplevel);
		refresh_toplevel_icon(toplevel);
	}
}

static void read_xwayland_net_wm_icon(struct toplevel *toplevel) {
	free(toplevel->net_wm_icon_pixels);
	toplevel->net_wm_icon_pixels = NULL;
	toplevel->net_wm_icon_width = 0;
	toplevel->net_wm_icon_height = 0;
	toplevel->net_wm_icon_count = 0;
	toplevel->net_wm_icon_checksum = 0;
	toplevel->net_wm_icon_truncated = false;
	xcb_connection_t *connection =
		xwayland_connection(toplevel->server);
	if (connection == NULL || toplevel->server->atom_net_wm_icon == XCB_ATOM_NONE)
		return;
	/* Bound untrusted icon data while accepting one complete 256x256 icon. */
	const uint32_t max_words = 256 * 256 + 2;
	xcb_get_property_cookie_t cookie = xcb_get_property(connection, false,
		toplevel->xwayland->window_id, toplevel->server->atom_net_wm_icon,
		XCB_ATOM_CARDINAL, 0, max_words);
	xcb_get_property_reply_t *reply = xcb_get_property_reply(connection, cookie, NULL);
	if (reply == NULL || reply->format != 32) {
		free(reply);
		refresh_toplevel_icon(toplevel);
		return;
	}
	const uint32_t *values = xcb_get_property_value(reply);
	toplevel->net_wm_icon_truncated = reply->bytes_after != 0;
	size_t length = (size_t)xcb_get_property_value_length(reply) / sizeof(*values);
	size_t index = 0;
	uint32_t checksum = UINT32_C(2166136261);
	while (index + 2 <= length) {
		uint32_t width = values[index++];
		uint32_t height = values[index++];
		if (width == 0 || height == 0 || width > 4096 || height > 4096 ||
				(uint64_t)width * height > length - index) break;
		size_t pixels = (size_t)width * height;
		if (toplevel->net_wm_icon_pixels == NULL && width <= 256 && height <= 256) {
			toplevel->net_wm_icon_pixels = malloc(pixels *
				sizeof(*toplevel->net_wm_icon_pixels));
			if (toplevel->net_wm_icon_pixels != NULL) {
				memcpy(toplevel->net_wm_icon_pixels, &values[index],
					pixels * sizeof(*toplevel->net_wm_icon_pixels));
				toplevel->net_wm_icon_width = width;
				toplevel->net_wm_icon_height = height;
			}
		}
		++toplevel->net_wm_icon_count;
		for (size_t i = 0; i < pixels; ++i) {
			checksum ^= values[index + i];
			checksum *= UINT32_C(16777619);
		}
		index += pixels;
	}
	if (toplevel->net_wm_icon_count != 0)
		toplevel->net_wm_icon_checksum = checksum;
	free(reply);
	refresh_toplevel_icon(toplevel);
}

static void read_xwayland_wm_hints_icon(struct toplevel *toplevel) {
	free(toplevel->wm_hints_icon_bits);
	toplevel->wm_hints_icon_bits = NULL;
	toplevel->wm_hints_icon_width = 0;
	toplevel->wm_hints_icon_height = 0;
	toplevel->wm_hints_icon_window_width = 0;
	toplevel->wm_hints_icon_window_height = 0;
	xcb_icccm_wm_hints_t *hints = toplevel->xwayland->hints;
	xcb_connection_t *connection = xwayland_connection(toplevel->server);
	if (hints == NULL || connection == NULL) {
		refresh_toplevel_icon(toplevel);
		return;
	}
	if ((hints->flags & XCB_ICCCM_WM_HINT_ICON_WINDOW) != 0 &&
			hints->icon_window != XCB_WINDOW_NONE) {
		xcb_get_geometry_reply_t *window_geometry = xcb_get_geometry_reply(
			connection, xcb_get_geometry(connection, hints->icon_window), NULL);
		if (window_geometry != NULL && window_geometry->width > 0 &&
				window_geometry->height > 0 && window_geometry->width <= 256 &&
				window_geometry->height <= 256) {
			toplevel->wm_hints_icon_window_width = window_geometry->width;
			toplevel->wm_hints_icon_window_height = window_geometry->height;
		}
		free(window_geometry);
	}
	if ((hints->flags & XCB_ICCCM_WM_HINT_ICON_PIXMAP) == 0 ||
			hints->icon_pixmap == XCB_PIXMAP_NONE) {
		refresh_toplevel_icon(toplevel);
		return;
	}
	xcb_get_geometry_reply_t *geometry = xcb_get_geometry_reply(connection,
		xcb_get_geometry(connection, hints->icon_pixmap), NULL);
	if (geometry == NULL || geometry->depth != 1 || geometry->width == 0 ||
			geometry->height == 0 || geometry->width > 256 ||
			geometry->height > 256) {
		free(geometry);
		refresh_toplevel_icon(toplevel);
		return;
	}
	xcb_get_image_reply_t *image = xcb_get_image_reply(connection,
		xcb_get_image(connection, XCB_IMAGE_FORMAT_Z_PIXMAP,
			hints->icon_pixmap, 0, 0, geometry->width, geometry->height,
			UINT32_MAX), NULL);
	if (image == NULL) {
		free(geometry);
		refresh_toplevel_icon(toplevel);
		return;
	}
	const unsigned char *source = xcb_get_image_data(image);
	size_t source_length = (size_t)xcb_get_image_data_length(image);
	size_t source_stride = source_length / geometry->height;
	size_t stride = ((size_t)geometry->width + 7u) / 8u;
	unsigned char *bits = calloc(geometry->height, stride);
	if (bits != NULL) {
		bool lsb = xcb_get_setup(connection)->bitmap_format_bit_order ==
			XCB_IMAGE_ORDER_LSB_FIRST;
		for (unsigned y = 0; y < geometry->height; ++y)
			for (unsigned x = 0; x < geometry->width; ++x) {
				size_t source_byte = (size_t)y * source_stride + x / 8u;
				unsigned source_bit = lsb ? x & 7u : 7u - (x & 7u);
				if (source_byte < source_length &&
						(source[source_byte] & (1u << source_bit)) != 0)
					bits[(size_t)y * stride + x / 8u] |=
						(unsigned char)(1u << (x & 7u));
			}
		toplevel->wm_hints_icon_bits = bits;
		toplevel->wm_hints_icon_width = geometry->width;
		toplevel->wm_hints_icon_height = geometry->height;
	}
	free(image);
	free(geometry);
	refresh_toplevel_icon(toplevel);
}

static void xwayland_deferred_sync(void *data) {
	struct toplevel *toplevel = data;
	bool parent_changed = false;
	toplevel->xwayland_sync_idle = NULL;
	xcb_connection_t *connection =
		xwayland_connection(toplevel->server);
	if (connection != NULL && toplevel->server->atom_wm_protocols != XCB_ATOM_NONE) {
		xcb_get_property_cookie_t cookie = xcb_get_property(connection, false,
			toplevel->xwayland->window_id, toplevel->server->atom_wm_protocols,
			XCB_ATOM_ATOM, 0, 1);
		xcb_get_property_reply_t *reply =
			xcb_get_property_reply(connection, cookie, NULL);
		if (reply == NULL || reply->type != XCB_ATOM_ATOM || reply->value_len == 0) {
			free(toplevel->xwayland->protocols);
			toplevel->xwayland->protocols = NULL;
			toplevel->xwayland->protocols_len = 0;
		}
		free(reply);
	}
	if (connection != NULL && toplevel->server->atom_wm_normal_hints != XCB_ATOM_NONE) {
		xcb_get_property_cookie_t cookie = xcb_get_property(connection, false,
			toplevel->xwayland->window_id, toplevel->server->atom_wm_normal_hints,
			XCB_ATOM_ANY, 0, 1);
		xcb_get_property_reply_t *reply =
			xcb_get_property_reply(connection, cookie, NULL);
		if (reply == NULL || reply->value_len == 0) {
			free(toplevel->xwayland->size_hints);
			toplevel->xwayland->size_hints = NULL;
		}
		free(reply);
	}
	if (connection != NULL && toplevel->server->atom_wm_transient_for != XCB_ATOM_NONE) {
		xcb_get_property_cookie_t cookie = xcb_get_property(connection, false,
			toplevel->xwayland->window_id,
			toplevel->server->atom_wm_transient_for, XCB_ATOM_WINDOW, 0, 1);
		xcb_get_property_reply_t *reply =
			xcb_get_property_reply(connection, cookie, NULL);
		struct wlr_xwayland_surface *parent = NULL;
		if (reply != NULL && reply->type == XCB_ATOM_WINDOW &&
				reply->value_len != 0) {
			xcb_window_t *window = xcb_get_property_value(reply);
			struct toplevel *parent_toplevel = window != NULL ?
				xwayland_toplevel_for_window(toplevel->server, *window) : NULL;
			if (parent_toplevel != NULL && parent_toplevel != toplevel)
				parent = parent_toplevel->xwayland;
			for (struct wlr_xwayland_surface *ancestor = parent;
					ancestor != NULL; ancestor = ancestor->parent)
				if (ancestor == toplevel->xwayland) parent = NULL;
		}
		if (toplevel->xwayland->parent != parent) {
			wl_list_remove(&toplevel->xwayland->parent_link);
			toplevel->xwayland->parent = parent;
			if (parent == NULL)
				wl_list_init(&toplevel->xwayland->parent_link);
			else
				wl_list_insert(&parent->children,
					&toplevel->xwayland->parent_link);
			parent_changed = true;
		}
		free(reply);
	}
	if (parent_changed) {
		update_toplevel_metadata(toplevel, false);
		position_xwayland_transient(toplevel);
	}
	manage_bufferless_start_iconified(toplevel);
}

static void schedule_xwayland_sync(struct toplevel *toplevel) {
	if (toplevel->xwayland_sync_idle != NULL) return;
	toplevel->xwayland_sync_idle = wl_event_loop_add_idle(
		wl_display_get_event_loop(toplevel->server->display),
		xwayland_deferred_sync, toplevel);
}

#if WLR_VERSION_MAJOR > 0 || WLR_VERSION_MINOR >= 19
static bool xwayland_root_has_area(xcb_connection_t *connection) {
	if (connection == NULL) return false;
	xcb_screen_iterator_t screens = xcb_setup_roots_iterator(
		xcb_get_setup(connection));
	if (screens.data == NULL) return false;
	xcb_get_geometry_reply_t *geometry = xcb_get_geometry_reply(connection,
		xcb_get_geometry(connection, screens.data->root), NULL);
	bool ready = geometry != NULL && geometry->width > 0 && geometry->height > 0;
	free(geometry);
	return ready;
}

static void finish_xwayland_map_retry(struct toplevel *toplevel) {
	if (toplevel->xwayland_map_retry == NULL) return;
	wl_event_source_remove(toplevel->xwayland_map_retry);
	toplevel->xwayland_map_retry = NULL;
}

static int xwayland_map_retry(void *data) {
	struct toplevel *toplevel = data;
	if (toplevel->associated || !toplevel->xwayland_map_requested) {
		finish_xwayland_map_retry(toplevel);
		return 0;
	}
	xcb_connection_t *connection = xwayland_connection(toplevel->server);
	if (!xwayland_root_has_area(connection)) {
		int delay_ms = enabled_output_count(toplevel->server) == 0 ? 100 : 10;
		(void)wl_event_source_timer_update(toplevel->xwayland_map_retry, delay_ms);
		return 0;
	}
	xcb_void_cookie_t cookie = xcb_map_window_checked(connection,
		toplevel->xwayland->window_id);
	xcb_generic_error_t *error = xcb_request_check(connection, cookie);
	if (error != NULL) {
		wlr_log(WLR_ERROR, "failed to map X11 window 0x%08" PRIx32
			" after output synchronization (X error %u)",
			toplevel->xwayland->window_id, error->error_code);
		free(error);
	}
	finish_xwayland_map_retry(toplevel);
	return 0;
}

static bool schedule_xwayland_map_retry(struct toplevel *toplevel) {
	if (toplevel->xwayland_map_retry == NULL) {
		toplevel->xwayland_map_retry = wl_event_loop_add_timer(
			wl_display_get_event_loop(toplevel->server->display),
			xwayland_map_retry, toplevel);
	}
	int delay_ms = enabled_output_count(toplevel->server) == 0 ? 100 : 10;
	return toplevel->xwayland_map_retry != NULL &&
		wl_event_source_timer_update(toplevel->xwayland_map_retry, delay_ms) == 0;
}
#endif

static void initialize_xwayland_border(struct toplevel *toplevel) {
	if (toplevel->border_initialized) return;
	toplevel->border_initialized = true;
	if (toplevel->xwayland->override_redirect) {
		toplevel->border_width = 0;
		return;
	}
	xcb_connection_t *connection =
		xwayland_connection(toplevel->server);
	if (connection != NULL) {
		xcb_get_geometry_cookie_t cookie = xcb_get_geometry(connection,
			toplevel->xwayland->window_id);
		xcb_get_geometry_reply_t *reply = xcb_get_geometry_reply(connection, cookie, NULL);
		if (reply != NULL) {
			toplevel->original_client_border = reply->border_width;
			free(reply);
		}
		if (toplevel->original_client_border > 0) {
			uint32_t border = 0;
			xcb_configure_window(connection, toplevel->xwayland->window_id,
				XCB_CONFIG_WINDOW_BORDER_WIDTH, &border);
			xcb_flush(connection);
		}
	}
	toplevel->border_width = toplevel->server->config.client_border_width ?
		toplevel->original_client_border :
		configured_border_width(toplevel->server);
}

static void xwayland_associate(struct wl_listener *listener, void *data) {
	(void)data;
	struct toplevel *toplevel = wl_container_of(listener, toplevel, associate);
	if (toplevel->associated || toplevel->xwayland->surface == NULL) return;
#if WLR_VERSION_MAJOR > 0 || WLR_VERSION_MINOR >= 19
	finish_xwayland_map_retry(toplevel);
#endif
	initialize_xwayland_border(toplevel);
	if (!create_xwayland_scene(toplevel)) return;
	toplevel->associated = true;
	toplevel->xwayland_was_associated = true;
	read_xwayland_icon_name(toplevel);
	read_xwayland_net_wm_icon(toplevel);
	read_xwayland_wm_hints_icon(toplevel);
	toplevel->map.notify = xwayland_surface_map;
	wl_signal_add(&toplevel->xwayland->surface->events.map, &toplevel->map);
	toplevel->unmap.notify = xwayland_surface_unmap;
	wl_signal_add(&toplevel->xwayland->surface->events.unmap, &toplevel->unmap);
	toplevel->commit.notify = xwayland_surface_commit;
	wl_signal_add(&toplevel->xwayland->surface->events.commit, &toplevel->commit);
	if (toplevel->xwayland->surface->mapped) {
		map_xwayland_toplevel(toplevel);
	} else if (wlr_surface_has_buffer(toplevel->xwayland->surface)) {
		/* Xwayland may commit its buffer and queue a frame callback before
		 * wlroots pairs WL_SURFACE_ID with this X window. The Xwayland role
		 * then misses that commit. Complete any pending callback after our
		 * listeners exist, and manage the retained buffer without depending on
		 * Xwayland producing another commit. */
		finish_surface_frame(toplevel->xwayland->surface);
		map_xwayland_toplevel(toplevel);
	}
	if (toplevel->mapped && toplevel->iconified &&
			toplevel->xwayland->surface->mapped)
		finish_surface_frame(toplevel->xwayland->surface);
}

static void xwayland_dissociate(struct wl_listener *listener, void *data) {
	(void)data;
	struct toplevel *toplevel = wl_container_of(listener, toplevel, dissociate);
	if (!toplevel->associated) return;
	unmanage_toplevel(toplevel);
	wl_list_remove(&toplevel->map.link);
	wl_list_remove(&toplevel->unmap.link);
	wl_list_remove(&toplevel->commit.link);
	destroy_xwayland_scene(toplevel);
	toplevel->associated = false;
	/* twm discards its managed-window record on client unmap. The next X11
	 * MapRequest is therefore a fresh rule snapshot, including StartIconified. */
	toplevel->rules_initialized = false;
	toplevel->auto_raise = false;
}

static void apply_xwayland_request_configure(struct toplevel *toplevel,
		const struct wlr_xwayland_surface_configure_event *event) {
	if (!toplevel->associated || !toplevel->mapped || toplevel->tree == NULL) {
		toplevel->pending_configure_mask = 0;
		configure_xwayland_client(toplevel, event->x, event->y,
			event->width, event->height);
		return;
	}
	if (toplevel->xwayland->override_redirect) {
		configure_xwayland_frame(toplevel, event->x, event->y,
			event->width, event->height);
		return;
	}
	struct wtwm_frame_geometry geometry;
	toplevel_geometry(toplevel, &geometry);
	int gravity_x = -1, gravity_y = -1;
	xwayland_gravity_offsets(toplevel, &gravity_x, &gravity_y);
	(void)gravity_x;
	uint16_t mask = toplevel->pending_configure_mask;
	toplevel->pending_configure_mask = 0;
	struct wtwm_window_position position;
	wtwm_configure_request_position(toplevel->tree->node.x,
		toplevel->tree->node.y, event->x, event->y,
		(mask & XCB_CONFIG_WINDOW_X) != 0,
		(mask & XCB_CONFIG_WINDOW_Y) != 0,
		&geometry, gravity_y, &position);
	int width = (mask & XCB_CONFIG_WINDOW_WIDTH) != 0 ?
		event->width : toplevel->width;
	int height = (mask & XCB_CONFIG_WINDOW_HEIGHT) != 0 ?
		event->height : toplevel->height;
	configure_xwayland_frame(toplevel, position.frame_x, position.frame_y,
		width, height);
}

static void xwayland_request_configure(struct wl_listener *listener, void *data) {
	struct toplevel *toplevel = wl_container_of(listener, toplevel, request_configure);
	apply_xwayland_request_configure(toplevel, data);
}

static char *read_xwayland_property_bytes(struct toplevel *toplevel,
		xcb_atom_t atom, size_t *length) {
	*length = 0;
	xcb_connection_t *connection = xwayland_connection(toplevel->server);
	if (connection == NULL) return NULL;
	xcb_get_property_reply_t *reply = xcb_get_property_reply(connection,
		xcb_get_property(connection, false, toplevel->xwayland->window_id,
			atom, XCB_ATOM_ANY, 0, 1024), NULL);
	if (reply == NULL || reply->format != 8) {
		free(reply);
		return NULL;
	}
	int byte_count = xcb_get_property_value_length(reply);
	if (byte_count <= 0) {
		free(reply);
		return NULL;
	}
	char *value = malloc((size_t)byte_count + 1);
	if (value != NULL) {
		memcpy(value, xcb_get_property_value(reply), (size_t)byte_count);
		value[byte_count] = '\0';
		*length = (size_t)byte_count;
	}
	free(reply);
	return value;
}

static void update_bufferless_xwayland_identity(struct toplevel *toplevel) {
	size_t name_length = 0;
	char *name = read_xwayland_property_bytes(toplevel, XCB_ATOM_WM_NAME,
		&name_length);
	size_t class_length = 0;
	char *class_data = read_xwayland_property_bytes(toplevel, XCB_ATOM_WM_CLASS,
		&class_length);
	char *instance = NULL;
	char *resource_class = NULL;
	if (class_data != NULL) {
		size_t instance_length = strnlen(class_data, class_length);
		instance = strndup(class_data, instance_length);
		if (instance_length < class_length) {
			const char *class_start = class_data + instance_length + 1;
			size_t remaining = class_length - instance_length - 1;
			resource_class = strndup(class_start,
				strnlen(class_start, remaining));
		}
	}
	free(toplevel->xwayland_direct_name);
	toplevel->xwayland_direct_name = name;
	free(toplevel->xwayland_direct_instance);
	toplevel->xwayland_direct_instance = instance;
	free(toplevel->xwayland_direct_class);
	toplevel->xwayland_direct_class = resource_class;
	free(class_data);
	(void)name_length;
}

static void manage_bufferless_start_iconified(struct toplevel *toplevel) {
	const struct wtwm_config *config = &toplevel->server->config;
	const struct wtwm_string_list *start_iconified =
		&config->start_iconified_windows;
	if (!toplevel->xwayland_map_requested || toplevel->mapped ||
			toplevel->associated ||
			toplevel->xwayland->override_redirect ||
			!toplevel_matches(start_iconified, toplevel))
		return;
	toplevel->start_iconified_match = true;
	initialize_xwayland_border(toplevel);
	read_xwayland_icon_name(toplevel);
	read_xwayland_net_wm_icon(toplevel);
	read_xwayland_wm_hints_icon(toplevel);
	if (create_xwayland_frame_scene(toplevel)) map_xwayland_toplevel(toplevel);
}

static void xwayland_set_title(struct wl_listener *listener, void *data) {
	(void)data;
	struct toplevel *toplevel = wl_container_of(listener, toplevel, set_title);
	update_toplevel_metadata(toplevel, true);
	manage_bufferless_start_iconified(toplevel);
}

static void xwayland_set_class(struct wl_listener *listener, void *data) {
	(void)data;
	struct toplevel *toplevel = wl_container_of(listener, toplevel, set_class);
	update_toplevel_metadata(toplevel, false);
	manage_bufferless_start_iconified(toplevel);
}

static void xwayland_set_parent(struct wl_listener *listener, void *data) {
	(void)data;
	struct toplevel *toplevel = wl_container_of(listener, toplevel, set_parent);
	update_toplevel_metadata(toplevel, false);
	position_xwayland_transient(toplevel);
}

static void xwayland_set_hints(struct wl_listener *listener, void *data) {
	(void)data;
	struct toplevel *toplevel = wl_container_of(listener, toplevel, set_hints);
	read_xwayland_wm_hints_icon(toplevel);
	if (toplevel->mapped && toplevel->xwayland->hints != NULL &&
			(toplevel->xwayland->hints->flags & XCB_ICCCM_WM_HINT_X_URGENCY) != 0)
		wlr_log(WLR_DEBUG, "X11 window 0x%08" PRIx32 " requests attention",
			toplevel->xwayland->window_id);
	/* wlroots may deliver the initial pointer crossing before WM_HINTS.  twm
	 * reads those hints before dispatching the crossing, so finish the direct
	 * input-focus half when the late property arrives without duplicating
	 * activation or WM_TAKE_FOCUS. */
	if (toplevel->mapped && toplevel->server->focus_root &&
			toplevel->server->pointer_toplevel == toplevel &&
			toplevel->server->focus == toplevel) {
		struct wtwm_focus_enter_result result = wtwm_focus_enter(
			&(struct wtwm_focus_enter_input){
				.focus_root = true,
				.surface = WTWM_FOCUS_SURFACE_FRAME,
				.title_focus = !toplevel->server->config.no_title_focus,
				.has_title = toplevel->decorated,
				.global_no_titlebar = toplevel->server->config.no_title,
				.input_hint = xwayland_input_hint_true(toplevel),
			});
		if (result.set_input_focus)
			focus_toplevel(toplevel, true, false, "frame");
	}
}

static void xwayland_set_geometry(struct wl_listener *listener, void *data) {
	(void)data;
	struct toplevel *toplevel = wl_container_of(listener, toplevel, set_geometry);
	int previous_x = toplevel->tree != NULL ? toplevel->tree->node.x : 0;
	int previous_y = toplevel->tree != NULL ? toplevel->tree->node.y : 0;
	int previous_width = toplevel->width;
	int previous_height = toplevel->height;
	(void)sanitize_toplevel_client_size(toplevel, "xwayland_geometry",
		toplevel->xwayland->width, toplevel->xwayland->height,
		&toplevel->width, &toplevel->height);
	if (toplevel->tree != NULL) {
		int x = toplevel->xwayland->x;
		int y = toplevel->xwayland->y;
		if (!toplevel->xwayland->override_redirect) {
			x -= toplevel_content_x(toplevel);
			y -= toplevel_content_y(toplevel);
		}
		wlr_scene_node_set_position(&toplevel->tree->node, x, y);
		if (toplevel->mapped && !toplevel->xwayland->override_redirect) {
			toplevel->frame_x = x;
			toplevel->frame_y = y;
			toplevel->frame_positioned = true;
		}
		update_decoration(toplevel);
	}
	if (toplevel->tree != NULL && (toplevel->tree->node.x != previous_x ||
			toplevel->tree->node.y != previous_y ||
			toplevel->width != previous_width ||
			toplevel->height != previous_height))
		test_trace_toplevel_event(toplevel, "configure", "client");
}

static void xwayland_set_override_redirect(struct wl_listener *listener, void *data) {
	(void)data;
	struct toplevel *toplevel =
		wl_container_of(listener, toplevel, set_override_redirect);
	if (!toplevel->associated) return;
	bool remap = toplevel->mapped;
	if (remap) unmanage_toplevel(toplevel);
	destroy_xwayland_scene(toplevel);
	toplevel->border_initialized = false;
	initialize_xwayland_border(toplevel);
	if (!create_xwayland_scene(toplevel)) return;
	if (remap) map_xwayland_toplevel(toplevel);
}

static void xwayland_surface_destroy(struct wl_listener *listener, void *data) {
	(void)data;
	struct toplevel *toplevel = wl_container_of(listener, toplevel, destroy);
	unmanage_toplevel(toplevel);
	test_trace_toplevel_event(toplevel, "destroy", "client");
	if (toplevel->associated) {
		wl_list_remove(&toplevel->map.link);
		wl_list_remove(&toplevel->unmap.link);
		wl_list_remove(&toplevel->commit.link);
	}
	if (toplevel->tree != NULL) destroy_xwayland_scene(toplevel);
	if (toplevel->xwayland_sync_idle != NULL)
		wl_event_source_remove(toplevel->xwayland_sync_idle);
#if WLR_VERSION_MAJOR > 0 || WLR_VERSION_MINOR >= 19
	finish_xwayland_map_retry(toplevel);
#endif
	wl_list_remove(&toplevel->associate.link);
	wl_list_remove(&toplevel->dissociate.link);
	wl_list_remove(&toplevel->destroy.link);
	wl_list_remove(&toplevel->request_configure.link);
	wl_list_remove(&toplevel->set_title.link);
	wl_list_remove(&toplevel->set_class.link);
	wl_list_remove(&toplevel->set_parent.link);
	wl_list_remove(&toplevel->set_hints.link);
	wl_list_remove(&toplevel->set_override_redirect.link);
	wl_list_remove(&toplevel->set_geometry.link);
	wl_list_remove(&toplevel->xwayland_link);
	reset_xwayland_colormap_cache(toplevel);
	free(toplevel->icon_name);
	free(toplevel->xwayland_direct_name);
	free(toplevel->xwayland_direct_instance);
	free(toplevel->xwayland_direct_class);
	clear_icon_manager_render_cache(toplevel);
	free(toplevel->net_wm_icon_pixels);
	free(toplevel->wm_hints_icon_bits);
	toplevel->xwayland->data = NULL;
	free(toplevel);
}

static void new_xwayland_surface(struct wl_listener *listener, void *data) {
	struct server *server = wl_container_of(listener, server, xwayland_new_surface);
	struct wlr_xwayland_surface *xwayland = data;
	struct toplevel *toplevel = calloc(1, sizeof(*toplevel));
	if (toplevel == NULL) return;
	toplevel->server = server;
	toplevel->xwayland = xwayland;
	toplevel->icon_identity = ++server->next_icon_identity;
	test_trace_assign_id(toplevel);
	(void)sanitize_toplevel_client_size(toplevel, "xwayland_create",
		xwayland->width, xwayland->height,
		&toplevel->width, &toplevel->height);
	toplevel->border_width = configured_border_width(server);
	toplevel->title_bar_height = configured_title_bar_height(server);
	wl_list_init(&toplevel->link);
	wl_list_insert(&server->xwayland_views, &toplevel->xwayland_link);
	xwayland->data = toplevel;
	toplevel->associate.notify = xwayland_associate;
	wl_signal_add(&xwayland->events.associate, &toplevel->associate);
	toplevel->dissociate.notify = xwayland_dissociate;
	wl_signal_add(&xwayland->events.dissociate, &toplevel->dissociate);
	toplevel->destroy.notify = xwayland_surface_destroy;
	wl_signal_add(&xwayland->events.destroy, &toplevel->destroy);
	toplevel->request_configure.notify = xwayland_request_configure;
	wl_signal_add(&xwayland->events.request_configure, &toplevel->request_configure);
	toplevel->set_title.notify = xwayland_set_title;
	wl_signal_add(&xwayland->events.set_title, &toplevel->set_title);
	toplevel->set_class.notify = xwayland_set_class;
	wl_signal_add(&xwayland->events.set_class, &toplevel->set_class);
	toplevel->set_parent.notify = xwayland_set_parent;
	wl_signal_add(&xwayland->events.set_parent, &toplevel->set_parent);
	toplevel->set_hints.notify = xwayland_set_hints;
	wl_signal_add(&xwayland->events.set_hints, &toplevel->set_hints);
	toplevel->set_override_redirect.notify = xwayland_set_override_redirect;
	wl_signal_add(&xwayland->events.set_override_redirect,
		&toplevel->set_override_redirect);
	toplevel->set_geometry.notify = xwayland_set_geometry;
	wl_signal_add(&xwayland->events.set_geometry, &toplevel->set_geometry);
	/* twm manages an X MapRequest before the client has painted.  Rootless
	 * Xwayland may intentionally defer wl_surface buffers for minimized
	 * windows, so the user event hook below builds the logical icon and manager
	 * entry directly from X11 metadata when StartIconified matches.  Association
	 * attaches content if the window is deiconified later. */
	manage_bufferless_start_iconified(toplevel);
	schedule_xwayland_sync(toplevel);
}

static struct toplevel *xwayland_toplevel_for_window(struct server *server,
		xcb_window_t window) {
	struct toplevel *toplevel;
	wl_list_for_each(toplevel, &server->xwayland_views, xwayland_link) {
		if (toplevel->xwayland->window_id == window) return toplevel;
	}
	return NULL;
}

static void restack_xwayland_toplevel(struct toplevel *toplevel,
		xcb_window_t sibling_window, uint8_t mode) {
	if (!toplevel->mapped || toplevel->xwayland->override_redirect ||
			(mode != XCB_STACK_MODE_ABOVE && mode != XCB_STACK_MODE_BELOW)) return;
	struct toplevel *sibling = xwayland_toplevel_for_window(
		toplevel->server, sibling_window);
	if (sibling != NULL && (!sibling->mapped || sibling->xwayland->override_redirect))
		sibling = NULL;
	wlr_xwayland_surface_restack(toplevel->xwayland,
		sibling != NULL ? sibling->xwayland : NULL, mode);
	wl_list_remove(&toplevel->link);
	if (sibling == NULL) {
		if (mode == XCB_STACK_MODE_ABOVE) {
			wlr_scene_node_raise_to_top(&toplevel->tree->node);
			wl_list_insert(&toplevel->server->toplevels, &toplevel->link);
		} else {
			wlr_scene_node_lower_to_bottom(&toplevel->tree->node);
			wl_list_insert(toplevel->server->toplevels.prev, &toplevel->link);
		}
	} else if (mode == XCB_STACK_MODE_ABOVE) {
		wlr_scene_node_place_above(&toplevel->tree->node, &sibling->tree->node);
		wl_list_insert(sibling->link.prev, &toplevel->link);
	} else {
		wlr_scene_node_place_below(&toplevel->tree->node, &sibling->tree->node);
		wl_list_insert(&sibling->link, &toplevel->link);
	}
	test_trace_toplevel_event(toplevel, "restack", "frame");
}

static void configure_override_redirect(xcb_connection_t *connection,
		xcb_configure_request_event_t *event) {
	uint32_t values[7];
	size_t length = 0;
	if (event->value_mask & XCB_CONFIG_WINDOW_X) values[length++] = (uint32_t)event->x;
	if (event->value_mask & XCB_CONFIG_WINDOW_Y) values[length++] = (uint32_t)event->y;
	if (event->value_mask & XCB_CONFIG_WINDOW_WIDTH) values[length++] = event->width;
	if (event->value_mask & XCB_CONFIG_WINDOW_HEIGHT) values[length++] = event->height;
	if (event->value_mask & XCB_CONFIG_WINDOW_BORDER_WIDTH)
		values[length++] = event->border_width;
	if (event->value_mask & XCB_CONFIG_WINDOW_SIBLING) values[length++] = event->sibling;
	if (event->value_mask & XCB_CONFIG_WINDOW_STACK_MODE) values[length++] = event->stack_mode;
	if (length != 0)
		xcb_configure_window(connection, event->window, event->value_mask, values);
	xcb_flush(connection);
}

#if WLR_VERSION_MAJOR > 0 || WLR_VERSION_MINOR >= 19
static bool xwayland_user_event(struct wlr_xwayland *xwayland,
		xcb_generic_event_t *event) {
	(void)xwayland;
#else
static int xwayland_user_event(struct wlr_xwm *xwm, xcb_generic_event_t *event) {
	(void)xwm;
#endif
	struct server *server = xwayland_event_server;
	if (server == NULL || server->xwayland == NULL) return 0;
	uint8_t type = event->response_type & ~UINT8_C(0x80);
#if WLR_VERSION_MAJOR > 0 || WLR_VERSION_MINOR >= 19
	if (type == XCB_CLIENT_MESSAGE) {
		xcb_client_message_event_t *message =
			(xcb_client_message_event_t *)event;
		if (message->format == 32 && message->type == XCB_ATOM_NONE &&
				message->data.data32[0] == WTWM_XWAYLAND_WAKE_MAGIC_0 &&
				message->data.data32[1] == WTWM_XWAYLAND_WAKE_MAGIC_1)
			return true;
	}
#endif
	if (type == XCB_FOCUS_IN) {
		xcb_focus_in_event_t *focus = (xcb_focus_in_event_t *)event;
		/* Managed X11 focus follows the twm model above. Consuming FocusIn
		 * prevents wlroots' EWMH helper from replacing our direct ICCCM
		 * PointerRoot/client decision with its conflated activation policy. */
		struct toplevel *toplevel =
			xwayland_toplevel_for_window(server, focus->event);
		return toplevel != NULL && toplevel->associated &&
			!toplevel->xwayland->override_redirect;
	}
	if (type == XCB_PROPERTY_NOTIFY) {
		xcb_property_notify_event_t *property = (xcb_property_notify_event_t *)event;
		struct toplevel *toplevel =
			xwayland_toplevel_for_window(server, property->window);
		if (toplevel == NULL) return 0;
		if (property->atom == XCB_ATOM_WM_NAME ||
				property->atom == XCB_ATOM_WM_CLASS)
			update_bufferless_xwayland_identity(toplevel);
		else if (property->atom == server->atom_wm_icon_name)
			read_xwayland_icon_name(toplevel);
		else if (property->atom == server->atom_net_wm_icon)
			read_xwayland_net_wm_icon(toplevel);
		else if (property->atom == server->atom_wm_colormap_windows)
			reset_xwayland_colormap_cache(toplevel);
		else if (property->atom == server->atom_wm_normal_hints ||
				property->atom == server->atom_wm_protocols ||
				property->atom == server->atom_wm_transient_for)
			schedule_xwayland_sync(toplevel);
		return 0;
	}
	if (type == XCB_MAP_REQUEST) {
		xcb_map_request_event_t *map = (xcb_map_request_event_t *)event;
		struct toplevel *toplevel =
			xwayland_toplevel_for_window(server, map->window);
		if (toplevel != NULL) {
			toplevel->xwayland_map_requested = true;
			update_bufferless_xwayland_identity(toplevel);
			read_xwayland_icon_name(toplevel);
			reserve_icon_manager_toplevel(toplevel);
			manage_bufferless_start_iconified(toplevel);
		}
#if WLR_VERSION_MAJOR > 0 || WLR_VERSION_MINOR >= 19
		xcb_connection_t *connection =
			xwayland_connection(server);
		bool root_ready = xwayland_root_has_area(connection);
		if (!root_ready && toplevel != NULL) {
			if (enabled_output_count(server) == 0 &&
					create_xwayland_frame_scene(toplevel))
				map_xwayland_toplevel(toplevel);
			if (schedule_xwayland_map_retry(toplevel)) return true;
		}
#endif
		/* Preserve wlroots' default map path once Xwayland has a usable root.
		 * The 0.19+ retry above consumes only the zero-sized-root case and maps it
		 * after Xwayland has processed the compositor's output globals. */
		return 0;
	}
	if (type != XCB_CONFIGURE_REQUEST) return 0;
	xcb_configure_request_event_t *configure =
		(xcb_configure_request_event_t *)event;
	struct toplevel *toplevel =
		xwayland_toplevel_for_window(server, configure->window);
	if (toplevel == NULL) return 0;
	toplevel->pending_configure_mask = configure->value_mask;
	if (toplevel->xwayland->override_redirect) {
		xcb_connection_t *connection = xwayland_connection(server);
		if (connection != NULL) configure_override_redirect(connection, configure);
		return 1;
	}
	if (configure->value_mask & XCB_CONFIG_WINDOW_STACK_MODE) {
		xcb_window_t sibling = configure->value_mask & XCB_CONFIG_WINDOW_SIBLING ?
			configure->sibling : XCB_WINDOW_NONE;
		restack_xwayland_toplevel(toplevel, sibling, configure->stack_mode);
	}
	uint16_t geometry = XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y |
		XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT;
#if WLR_VERSION_MAJOR > 0 || WLR_VERSION_MINOR >= 19
	if (configure->value_mask & geometry) {
		struct wlr_xwayland_surface_configure_event request = {
			.surface = toplevel->xwayland,
			.x = configure->value_mask & XCB_CONFIG_WINDOW_X ?
				configure->x : toplevel->xwayland->x,
			.y = configure->value_mask & XCB_CONFIG_WINDOW_Y ?
				configure->y : toplevel->xwayland->y,
			.width = configure->value_mask & XCB_CONFIG_WINDOW_WIDTH ?
				configure->width : toplevel->xwayland->width,
			.height = configure->value_mask & XCB_CONFIG_WINDOW_HEIGHT ?
				configure->height : toplevel->xwayland->height,
			.mask = configure->value_mask,
		};
		apply_xwayland_request_configure(toplevel, &request);
		return true;
	}
#endif
	return (configure->value_mask & geometry) == 0 ? 1 : 0;
}

static struct popup *popup_from_xdg(struct server *server,
	struct wlr_xdg_popup *xdg) {
	struct popup *popup;
	wl_list_for_each(popup, &server->popups, link) {
		if (popup->xdg == xdg) return popup;
	}
	return NULL;
}

static bool popup_parent_info(struct server *server, struct wlr_surface *surface,
	struct toplevel **root, unsigned *depth) {
	struct wlr_xdg_surface *parent = wlr_xdg_surface_try_from_wlr_surface(surface);
	if (parent == NULL) return false;
	if (parent->role == WLR_XDG_SURFACE_ROLE_TOPLEVEL && parent->toplevel != NULL) {
		struct toplevel *toplevel = toplevel_from_xdg(parent->toplevel);
		if (toplevel == NULL || !toplevel->mapped ||
			parent->data != toplevel->content) return false;
		*root = toplevel;
		*depth = 1;
		return true;
	}
	if (parent->role == WLR_XDG_SURFACE_ROLE_POPUP && parent->popup != NULL) {
		struct popup *popup = popup_from_xdg(server, parent->popup);
		if (popup == NULL || !popup->mapped || popup->root == NULL ||
			!popup->root->mapped || popup->tree == NULL || parent->data != popup->tree)
			return false;
		*root = popup->root;
		*depth = popup->depth + 1;
		return true;
	}
	return false;
}

static bool sync_popup_position(struct popup *popup) {
	struct toplevel *root = popup->root;
	if (popup->tree == NULL || root == NULL || root->xdg == NULL ||
			root->content == NULL) return false;
	int content_x = 0;
	int content_y = 0;
	if (!wlr_scene_node_coords(&root->content->node, &content_x, &content_y))
		return false;
	struct wlr_box root_geometry;
	wtwm_xdg_surface_get_geometry(root->xdg->base, &root_geometry);
	int popup_x = 0;
	int popup_y = 0;
	wlr_xdg_popup_get_toplevel_coords(popup->xdg,
		popup->xdg->current.geometry.x, popup->xdg->current.geometry.y,
		&popup_x, &popup_y);
	wlr_scene_node_set_position(&popup->tree->node,
		content_x - root_geometry.x + popup_x,
		content_y - root_geometry.y + popup_y);
	return true;
}

static void sync_toplevel_popups(struct toplevel *toplevel) {
	if (toplevel == NULL || toplevel->xdg == NULL) return;
	struct popup *popup;
	wl_list_for_each(popup, &toplevel->server->popups, link) {
		if (popup->root == toplevel) sync_popup_position(popup);
	}
}

static bool surface_belongs_to_popup(struct wlr_surface *surface,
	struct popup *target) {
	if (surface == NULL) return false;
	surface = wlr_surface_get_root_surface(surface);
	struct wlr_xdg_popup *popup;
	while ((popup = wlr_xdg_popup_try_from_wlr_surface(surface)) != NULL) {
		if (popup == target->xdg) return true;
		if (popup->parent == NULL) return false;
		surface = wlr_surface_get_root_surface(popup->parent);
	}
	return false;
}

static bool popup_constraint_box(struct popup *popup, struct wlr_box *box) {
	struct toplevel *root = popup->root;
	if (root == NULL || !root->mapped || root->content == NULL) return false;
	int geometry_lx = 0, geometry_ly = 0;
	if (!wlr_scene_node_coords(&root->content->node, &geometry_lx, &geometry_ly))
		return false;
	struct wlr_box geometry;
	wtwm_xdg_surface_get_geometry(root->xdg->base, &geometry);
	struct wlr_output *output = wlr_output_layout_output_at(
		root->server->output_layout,
		geometry_lx + geometry.width / 2.0,
		geometry_ly + geometry.height / 2.0);
	if (output == NULL)
		output = wlr_output_layout_get_center_output(root->server->output_layout);
	if (output == NULL) return false;
	wlr_output_layout_get_box(root->server->output_layout, output, box);
	int surface_lx = geometry_lx - geometry.x;
	int surface_ly = geometry_ly - geometry.y;
	box->x -= surface_lx;
	box->y -= surface_ly;
	return box->width > 0 && box->height > 0;
}

static bool popup_positioner_valid(struct popup *popup, const char *boundary) {
	const struct wlr_xdg_positioner_rules *rules =
		&popup->xdg->scheduled.rules;
	const struct wlr_box *geometry = &popup->xdg->scheduled.geometry;
	struct wtwm_client_positioner positioner = {
		.width = rules->size.width,
		.height = rules->size.height,
		.anchor_x = rules->anchor_rect.x,
		.anchor_y = rules->anchor_rect.y,
		.anchor_width = rules->anchor_rect.width,
		.anchor_height = rules->anchor_rect.height,
		.parent_width = rules->parent_size.width,
		.parent_height = rules->parent_size.height,
		.offset_x = rules->offset.x,
		.offset_y = rules->offset.y,
		.geometry_x = geometry->x,
		.geometry_y = geometry->y,
		.geometry_width = geometry->width,
		.geometry_height = geometry->height,
	};
	enum wtwm_client_positioner_error error =
		wtwm_client_positioner_validate(&positioner);
	if (error == WTWM_POSITIONER_VALID) return true;
	wlr_log(WLR_DEBUG,
		"event=client_size protocol=xdg_shell role=popup boundary=%s "
		"outcome=rejected field=%s width=%d height=%d limit=%d",
		boundary, wtwm_client_positioner_error_name(error),
		positioner.width, positioner.height, WTWM_CLIENT_SIZE_MAX);
	return false;
}

static bool configure_popup(struct popup *popup) {
	if (!popup_positioner_valid(popup, "popup_configure")) {
		wlr_xdg_popup_destroy(popup->xdg);
		return false;
	}
	struct wlr_box box;
	if (popup_constraint_box(popup, &box))
		wlr_xdg_popup_unconstrain_from_box(popup->xdg, &box);
	else
		wlr_xdg_surface_schedule_configure(popup->xdg->base);
	return true;
}

static void popup_map(struct wl_listener *listener, void *data) {
	(void)data;
	struct popup *popup = wl_container_of(listener, popup, map);
	popup->mapped = true;
	sync_popup_position(popup);
	wlr_scene_node_raise_to_top(&popup->tree->node);
}

static void popup_unmap(struct wl_listener *listener, void *data) {
	(void)data;
	struct popup *popup = wl_container_of(listener, popup, unmap);
	popup->mapped = false;
	if (surface_belongs_to_popup(
			popup->server->seat->pointer_state.focused_surface, popup))
		wlr_seat_pointer_clear_focus(popup->server->seat);
}

static void popup_commit(struct wl_listener *listener, void *data) {
	(void)data;
	struct popup *popup = wl_container_of(listener, popup, commit);
	if (popup->xdg->base->initial_commit && !configure_popup(popup)) return;
	sync_popup_position(popup);
}

static void popup_reposition(struct wl_listener *listener, void *data) {
	(void)data;
	struct popup *popup = wl_container_of(listener, popup, reposition);
	(void)configure_popup(popup);
}

static void popup_scene_destroy(struct wl_listener *listener, void *data) {
	(void)data;
	struct popup *popup = wl_container_of(listener, popup, scene_destroy);
	if (popup->xdg->base->data == popup->tree) popup->xdg->base->data = NULL;
	popup->tree = NULL;
	wl_list_remove(&popup->scene_destroy.link);
	wl_list_init(&popup->scene_destroy.link);
}

static void popup_destroy(struct wl_listener *listener, void *data) {
	(void)data;
	struct popup *popup = wl_container_of(listener, popup, destroy);
	popup->mapped = false;
	if (surface_belongs_to_popup(
			popup->server->seat->pointer_state.focused_surface, popup))
		wlr_seat_pointer_clear_focus(popup->server->seat);
	wl_list_remove(&popup->map.link);
	wl_list_remove(&popup->unmap.link);
	wl_list_remove(&popup->commit.link);
	wl_list_remove(&popup->reposition.link);
	wl_list_remove(&popup->destroy.link);
	if (popup->xdg->base->data == popup->tree) popup->xdg->base->data = NULL;
	if (popup->tree != NULL) wlr_scene_node_destroy(&popup->tree->node);
	wl_list_remove(&popup->link);
	free(popup);
}

static void new_popup(struct wl_listener *listener, void *data) {
	struct server *server = wl_container_of(listener, server, new_popup);
	struct wlr_xdg_popup *xdg = data;
	struct popup *popup = calloc(1, sizeof(*popup));
	if (popup == NULL) {
		wlr_xdg_popup_destroy(xdg);
		return;
	}
	popup->server = server;
	popup->xdg = xdg;
	wl_list_init(&popup->link);
	wl_list_init(&popup->scene_destroy.link);
	if (!popup_parent_info(server, xdg->parent,
			&popup->root, &popup->depth)) {
		wlr_log(WLR_ERROR, "%s",
			"dismissing xdg popup with an unmanaged parent");
		free(popup);
		wlr_xdg_popup_destroy(xdg);
		return;
	}
	if (!popup_positioner_valid(popup, "popup_create")) {
		free(popup);
		wlr_xdg_popup_destroy(xdg);
		return;
	}
	popup->tree = wlr_scene_xdg_surface_create(server->overlay_tree, xdg->base);
	if (popup->tree == NULL) {
		free(popup);
		wlr_xdg_popup_destroy(xdg);
		return;
	}
	popup->tree->node.data = popup->root;
	xdg->base->data = popup->tree;
	sync_popup_position(popup);
	popup->scene_destroy.notify = popup_scene_destroy;
	wl_signal_add(&popup->tree->node.events.destroy, &popup->scene_destroy);
	wl_list_insert(&server->popups, &popup->link);
	popup->map.notify = popup_map;
	wl_signal_add(&xdg->base->surface->events.map, &popup->map);
	popup->unmap.notify = popup_unmap;
	wl_signal_add(&xdg->base->surface->events.unmap, &popup->unmap);
	popup->commit.notify = popup_commit;
	wl_signal_add(&xdg->base->surface->events.commit, &popup->commit);
	popup->reposition.notify = popup_reposition;
	wl_signal_add(&xdg->events.reposition, &popup->reposition);
	popup->destroy.notify = popup_destroy;
	wl_signal_add(&xdg->events.destroy, &popup->destroy);
}

static void decoration_set_server_side(struct decoration *decoration) {
	if (!decoration->wlr->toplevel->base->initialized) return;
	if (decoration->waiting_for_initial_commit) {
		wl_list_remove(&decoration->commit.link);
		decoration->waiting_for_initial_commit = false;
	}
	wlr_xdg_toplevel_decoration_v1_set_mode(decoration->wlr,
		WLR_XDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
}

static void decoration_request_mode(struct wl_listener *listener, void *data) {
	(void)data;
	struct decoration *decoration = wl_container_of(listener, decoration, request_mode);
	decoration_set_server_side(decoration);
}

static void decoration_surface_commit(struct wl_listener *listener, void *data) {
	(void)data;
	struct decoration *decoration = wl_container_of(listener, decoration, commit);
	decoration_set_server_side(decoration);
}

static void decoration_destroy(struct wl_listener *listener, void *data) {
	(void)data;
	struct decoration *decoration = wl_container_of(listener, decoration, destroy);
	wl_list_remove(&decoration->request_mode.link);
	if (decoration->waiting_for_initial_commit)
		wl_list_remove(&decoration->commit.link);
	wl_list_remove(&decoration->destroy.link);
	free(decoration);
}

static void new_decoration(struct wl_listener *listener, void *data) {
	(void)listener;
	struct decoration *decoration = calloc(1, sizeof(*decoration));
	if (decoration == NULL) return;
	decoration->wlr = data;
	decoration->request_mode.notify = decoration_request_mode;
	wl_signal_add(&decoration->wlr->events.request_mode, &decoration->request_mode);
	decoration->commit.notify = decoration_surface_commit;
	wl_signal_add(&decoration->wlr->toplevel->base->surface->events.commit,
		&decoration->commit);
	decoration->waiting_for_initial_commit = true;
	decoration->destroy.notify = decoration_destroy;
	wl_signal_add(&decoration->wlr->events.destroy, &decoration->destroy);
	decoration_set_server_side(decoration);
}

#ifdef WTWM_TEST_CONTROL
static const char *toplevel_app_id(const struct toplevel *toplevel) {
	struct wtwm_client_identity identity = toplevel_identity(toplevel);
	const char *app_id = toplevel->xdg != NULL ? toplevel->xdg->app_id :
		identity.resource_class;
	return app_id != NULL ? app_id : "";
}

static void test_write(struct test_control *control, const char *format, ...) {
	if (control->client_fd < 0) return;
	va_list args;
	va_start(args, format);
	(void)vdprintf(control->client_fd, format, args);
	va_end(args);
}

static void test_write_json_string(struct test_control *control, const char *text) {
	test_write(control, "\"");
	if (text == NULL) text = "";
	for (const unsigned char *c = (const unsigned char *)text; *c != '\0'; ++c) {
		switch (*c) {
		case '\\': test_write(control, "\\\\"); break;
		case '"': test_write(control, "\\\""); break;
		case '\n': test_write(control, "\\n"); break;
		case '\r': test_write(control, "\\r"); break;
		case '\t': test_write(control, "\\t"); break;
		default:
			if (*c < 0x20) test_write(control, "\\u%04x", *c);
			else test_write(control, "%c", *c);
			break;
		}
	}
	test_write(control, "\"");
}

static void test_write_trace(struct test_control *control) {
	uint64_t first_sequence = control->trace_event_count != 0 ?
		control->trace_events[0].sequence : control->trace_next_sequence + 1;
	test_write(control,
		"OK TRACE {\"version\":1,\"first_seq\":%" PRIu64
		",\"next_seq\":%" PRIu64 ",\"dropped\":%" PRIu64 ",\"events\":[",
		first_sequence, control->trace_next_sequence, control->trace_dropped);
	for (size_t i = 0; i < control->trace_event_count; ++i) {
		const struct test_trace_event *event = &control->trace_events[i];
		if (i != 0) test_write(control, ",");
		test_write(control, "{\"seq\":%" PRIu64 ",\"event\":",
			event->sequence);
		test_write_json_string(control, event->event);
		test_write(control, ",\"context\":");
		test_write_json_string(control, event->context);
		test_write(control, ",\"window\":{\"id\":%" PRIu64 ",\"type\":",
			event->window_id);
		test_write_json_string(control, event->type);
		test_write(control, ",\"title\":");
		test_write_json_string(control, event->title);
		test_write(control, ",\"app_id\":");
		test_write_json_string(control, event->app_id);
		test_write(control, ",\"instance\":");
		test_write_json_string(control, event->instance);
		test_write(control, ",\"class\":");
		test_write_json_string(control, event->class_name);
		test_write(control, ",\"icon_name\":");
		test_write_json_string(control, event->icon_name);
		test_write(control,
			"},\"geometry\":{\"client\":{\"x\":%d,\"y\":%d,"
			"\"width\":%d,\"height\":%d},\"frame\":{\"x\":%d,\"y\":%d,"
			"\"width\":%d,\"height\":%d,\"outer_width\":%d,"
			"\"outer_height\":%d,\"border_width\":%d,"
			"\"title_bar_height\":%d,\"title_height\":%d,"
			"\"content_x\":%d,\"content_y\":%d}},"
			"\"state\":{\"mapped\":%s,\"iconified\":%s,\"focused\":%s,"
			"\"stack\":",
			event->client_x, event->client_y,
			event->client_width, event->client_height,
			event->frame_x, event->frame_y,
			event->frame_width, event->frame_height,
			event->outer_width, event->outer_height,
			event->border_width, event->title_bar_height,
			event->title_height, event->content_x, event->content_y,
			event->mapped ? "true" : "false",
			event->iconified ? "true" : "false",
			event->focused ? "true" : "false");
		if (event->stack < 0) test_write(control, "null");
		else test_write(control, "%d", event->stack);
		test_write(control, ",\"placement\":");
		test_write_json_string(control, event->placement);
		test_write(control, ",\"active\":%s}}",
			event->active ? "true" : "false");
	}
	test_write(control, "]}\n");
}

static void test_trace_clear(struct test_control *control) {
	control->trace_event_count = 0;
	control->trace_next_sequence = 0;
	control->trace_dropped = 0;
}

static const char *test_output_transform_name(enum wl_output_transform transform) {
	switch (transform) {
	case WL_OUTPUT_TRANSFORM_NORMAL: return "normal";
	case WL_OUTPUT_TRANSFORM_90: return "90";
	case WL_OUTPUT_TRANSFORM_180: return "180";
	case WL_OUTPUT_TRANSFORM_270: return "270";
	case WL_OUTPUT_TRANSFORM_FLIPPED: return "flipped";
	case WL_OUTPUT_TRANSFORM_FLIPPED_90: return "flipped-90";
	case WL_OUTPUT_TRANSFORM_FLIPPED_180: return "flipped-180";
	case WL_OUTPUT_TRANSFORM_FLIPPED_270: return "flipped-270";
	}
	return "invalid";
}

static const char *test_zoom_name(enum wtwm_action_type mode) {
	switch (mode) {
	case WTWM_ACTION_ZOOM: return "vertical";
	case WTWM_ACTION_HORIZOOM: return "horizontal";
	case WTWM_ACTION_FULLZOOM: return "full";
	case WTWM_ACTION_LEFTZOOM: return "left";
	case WTWM_ACTION_RIGHTZOOM: return "right";
	case WTWM_ACTION_TOPZOOM: return "top";
	case WTWM_ACTION_BOTTOMZOOM: return "bottom";
	default: return "none";
	}
}

static struct toplevel *test_managed_parent(struct server *server,
		const struct toplevel *child) {
	struct toplevel *candidate;
	wl_list_for_each(candidate, &server->toplevels, link)
		if (toplevel_is_transient_for(child, candidate)) return candidate;
	return NULL;
}

static bool test_toplevel_visible(const struct toplevel *toplevel) {
	return (toplevel->tree != NULL && toplevel->tree->node.enabled) ||
		(toplevel->icon_tree != NULL && toplevel->icon_tree->node.enabled);
}

static size_t test_visible_input_codes(const struct server *server,
		enum wtwm_input_device_type type, uint32_t *codes, size_t capacity) {
	size_t count = 0;
	for (size_t device_index = 0;
			device_index < server->input.device_count; ++device_index) {
		const struct wtwm_input_hotplug_device *device =
			&server->input.devices[device_index];
		if (device->type != type) continue;
		const struct wtwm_input_held *held = type == WTWM_INPUT_DEVICE_KEYBOARD ?
			device->keys : device->buttons;
		size_t held_count = type == WTWM_INPUT_DEVICE_KEYBOARD ?
			device->key_count : device->button_count;
		for (size_t held_index = 0; held_index < held_count; ++held_index) {
			if (!held[held_index].client_visible) continue;
			size_t at = 0;
			while (at < count && codes[at] < held[held_index].code) ++at;
			if (at < count && codes[at] == held[held_index].code) continue;
			if (count == capacity) return count;
			memmove(&codes[at + 1], &codes[at],
				(count - at) * sizeof(codes[0]));
			codes[at] = held[held_index].code;
			++count;
		}
	}
	return count;
}

static void test_write_codes(struct test_control *control,
		const struct wtwm_input_held *held, size_t count) {
	test_write(control, "[");
	for (size_t index = 0; index < count; ++index)
		test_write(control, "%s%u", index != 0 ? "," : "", held[index].code);
	test_write(control, "]");
}

static void test_write_code_values(struct test_control *control,
		const uint32_t *codes, size_t count) {
	test_write(control, "[");
	for (size_t index = 0; index < count; ++index)
		test_write(control, "%s%u", index != 0 ? "," : "", codes[index]);
	test_write(control, "]");
}

static const char *test_input_active_name(const struct server *server,
		enum wtwm_input_device_type type) {
	bool valid = type == WTWM_INPUT_DEVICE_KEYBOARD ?
		server->input.active_keyboard_valid : server->input.active_pointer_valid;
	uint64_t ordinal = type == WTWM_INPUT_DEVICE_KEYBOARD ?
		server->input.active_keyboard : server->input.active_pointer;
	const struct wtwm_input_hotplug_device *device = valid ?
		input_device_for_ordinal(&server->input, ordinal) : NULL;
	return device != NULL ? device->name : NULL;
}

static void test_write_diagnostic_dump(struct test_control *control,
		size_t max_windows) {
	struct server *server = control->server;
	size_t output_count = 0;
	struct output *output;
	wl_list_for_each(output, &server->outputs, link) ++output_count;
	size_t popup_count = 0;
	struct popup *popup;
	wl_list_for_each(popup, &server->popups, link) ++popup_count;
	size_t window_count = 0;
	struct toplevel *toplevel;
	wl_list_for_each(toplevel, &server->toplevels, link) ++window_count;

	test_write(control,
		"OK DUMP {\"schema\":\"wtwm-diagnostic-v1\",\"frame\":%" PRIu64
		",\"topology_epoch\":%" PRIu64 ",\"counts\":{\"outputs\":%zu,"
		"\"windows\":%zu,\"popups\":%zu,\"inputs\":%zu},\"windows\":[",
		server->frame_sequence, server->topology_epoch, output_count,
		window_count, popup_count, server->input.device_count);
	size_t emitted = 0;
	wl_list_for_each(toplevel, &server->toplevels, link) {
		if (emitted == max_windows) break;
		if (emitted != 0) test_write(control, ",");
		test_write(control, "{\"id\":%" PRIu64 ",\"protocol\":\"%s\",\"title\":",
			toplevel->test_id, toplevel_protocol_name(toplevel));
		test_write_json_string(control, toplevel->test_title);
		test_write(control,
			",\"mapped\":%s,\"iconified\":%s,\"width\":%d,\"height\":%d}",
			toplevel->mapped ? "true" : "false",
			toplevel->iconified ? "true" : "false",
			toplevel->width, toplevel->height);
		++emitted;
	}
	test_write(control, "],\"emitted_windows\":%zu,\"truncated\":%s}\n",
		emitted, emitted < window_count ? "true" : "false");
}

static void test_write_state(struct test_control *control) {
	struct server *server = control->server;
	struct wlr_surface *focused = server->seat->keyboard_state.focused_surface;
	struct toplevel *focused_toplevel = toplevel_for_surface(focused);
	test_write(control, "OK STATE {\"frame\":%" PRIu64
		",\"animation_ms\":%u,\"placement_seed\":%u,"
		"\"random_placement\":{\"next_x\":%d,\"next_y\":%d},"
		"\"cursor\":{\"x\":%.17g,\"y\":%.17g},\"focus_root\":%s,"
		"\"active\":",
		server->frame_sequence, control->animation_ms, server->placement_index,
		server->random_placement.next_x, server->random_placement.next_y,
		server->cursor->x, server->cursor->y,
		server->focus_root ? "true" : "false");
	if (server->focus == NULL) test_write(control, "null");
	else test_write_json_string(control, toplevel_title(server->focus));
	test_write(control, ",\"focus\":");
	if (focused_toplevel == NULL) test_write(control, "null");
	else test_write_json_string(control, toplevel_title(focused_toplevel));
	test_write(control, ",\"pointer_context\":");
	test_write_json_string(control, binding_context_name(server->pointer_context));
	test_write(control, ",\"pointer_window\":");
	if (server->pointer_toplevel == NULL) test_write(control, "null");
	else test_write_json_string(control, toplevel_title(server->pointer_toplevel));
	test_write(control, ",\"inputs\":[");
	for (size_t index = 0; index < server->input.device_count; ++index) {
		const struct wtwm_input_hotplug_device *device =
			&server->input.devices[index];
		if (index != 0) test_write(control, ",");
		test_write(control, "{\"name\":");
		test_write_json_string(control, device->name);
		test_write(control,
			",\"type\":\"%s\",\"ordinal\":%" PRIu64
			",\"last_activity\":%" PRIu64 ",\"active\":%s,\"pressed\":",
			device->type == WTWM_INPUT_DEVICE_KEYBOARD ? "keyboard" : "pointer",
			device->ordinal, device->last_activity,
			(device->type == WTWM_INPUT_DEVICE_KEYBOARD ?
				server->input.active_keyboard_valid &&
				server->input.active_keyboard == device->ordinal :
				server->input.active_pointer_valid &&
				server->input.active_pointer == device->ordinal) ? "true" : "false");
		if (device->type == WTWM_INPUT_DEVICE_KEYBOARD)
			test_write_codes(control, device->keys, device->key_count);
		else test_write_codes(control, device->buttons, device->button_count);
		test_write(control, ",\"modifiers\":");
		if (device->type == WTWM_INPUT_DEVICE_POINTER) {
			test_write(control, "null");
		} else {
			test_write(control,
				"{\"depressed\":%u,\"latched\":%u,\"locked\":%u,\"group\":%u}",
				device->modifiers.depressed, device->modifiers.latched,
				device->modifiers.locked, device->modifiers.group);
		}
		test_write(control, "}");
	}
	test_write(control, "],\"seat_capabilities\":[");
	bool wrote_capability = false;
	if (server->input.keyboard_count != 0) {
		test_write(control, "\"keyboard\"");
		wrote_capability = true;
	}
	if (server->input.pointer_count != 0)
		test_write(control, "%s\"pointer\"", wrote_capability ? "," : "");
	test_write(control,
		"],\"seat_modifiers\":{\"depressed\":%u,\"latched\":%u,"
		"\"locked\":%u,\"group\":%u},\"seat_pressed_keys\":",
		server->aggregate_keyboard.modifiers.depressed,
		server->aggregate_keyboard.modifiers.latched,
		server->aggregate_keyboard.modifiers.locked,
		server->aggregate_keyboard.modifiers.group);
	uint32_t keycodes[WTWM_INPUT_MAX_DEVICES * WTWM_INPUT_MAX_HELD_KEYS];
	size_t keycode_count = test_visible_input_codes(server,
		WTWM_INPUT_DEVICE_KEYBOARD, keycodes,
		sizeof(keycodes) / sizeof(keycodes[0]));
	test_write_code_values(control, keycodes, keycode_count);
	test_write(control, ",\"seat_pressed_buttons\":");
	uint32_t buttons[WTWM_INPUT_MAX_DEVICES * WTWM_INPUT_MAX_HELD_BUTTONS];
	size_t button_count = test_visible_input_codes(server,
		WTWM_INPUT_DEVICE_POINTER, buttons,
		sizeof(buttons) / sizeof(buttons[0]));
	test_write_code_values(control, buttons, button_count);
	test_write(control, ",\"active_keyboard\":");
	const char *active_keyboard = test_input_active_name(server,
		WTWM_INPUT_DEVICE_KEYBOARD);
	if (active_keyboard == NULL) test_write(control, "null");
	else test_write_json_string(control, active_keyboard);
	test_write(control, ",\"active_pointer\":");
	const char *active_pointer = test_input_active_name(server,
		WTWM_INPUT_DEVICE_POINTER);
	if (active_pointer == NULL) test_write(control, "null");
	else test_write_json_string(control, active_pointer);
	test_write(control, ",\"seat_keyboard_focus\":");
	if (focused_toplevel == NULL || server->input.keyboard_count == 0)
		test_write(control, "null");
	else test_write_json_string(control, toplevel_title(focused_toplevel));
	test_write(control, ",\"seat_pointer_focus\":");
	struct toplevel *pointer_focused = toplevel_for_surface(
		server->seat->pointer_state.focused_surface);
	if (pointer_focused == NULL || server->input.pointer_count == 0)
		test_write(control, "null");
	else test_write_json_string(control, toplevel_title(pointer_focused));
	test_write(control, ",\"topology_epoch\":%" PRIu64 ",\"outputs\":[",
		server->topology_epoch);
	struct wtwm_output_order *output_order = NULL;
	bool have_output_order = all_output_order_snapshot(server, &output_order);
	size_t active_index = 0;
	for (size_t position = 0; have_output_order &&
			position < wtwm_output_order_count(output_order); ++position) {
		struct output *output = wtwm_output_order_at(output_order, position);
		if (position != 0) test_write(control, ",");
		test_write(control, "{\"name\":");
		test_write_json_string(control, output->identity.name);
		test_write(control, ",\"ordinal\":%" PRIu64 ",\"index\":",
			output->identity.announcement_ordinal);
		bool active_output = output->wlr->enabled && output->in_layout;
		if (active_output) test_write(control, "%zu", active_index++);
		else test_write(control, "null");
		test_write(control,
			",\"enabled\":%s,\"mode\":{\"width\":%d,\"height\":%d,"
			"\"refresh_mhz\":%d},\"scale\":%.3f,\"transform\":",
			output->wlr->enabled ? "true" : "false",
			output->wlr->width, output->wlr->height, output->wlr->refresh,
			(double)output->wlr->scale);
		test_write_json_string(control,
			test_output_transform_name(output->wlr->transform));
		test_write(control, ",\"box\":");
		struct wlr_box box = {0};
		if (active_output)
			wlr_output_layout_get_box(server->output_layout, output->wlr, &box);
		if (!active_output || box.width <= 0 || box.height <= 0) {
			test_write(control, "null");
		} else {
			test_write(control,
				"{\"x\":%d,\"y\":%d,\"width\":%d,\"height\":%d}",
				box.x, box.y, box.width, box.height);
		}
		test_write(control, ",\"background\":");
		if (!active_output || output->background == NULL ||
				!output->background->node.enabled) {
			test_write(control, "null");
		} else {
			test_write(control,
				"{\"x\":%d,\"y\":%d,\"width\":%d,\"height\":%d}",
				output->background->node.x, output->background->node.y,
				output->background->width, output->background->height);
		}
		test_write(control, "}");
	}
	wtwm_output_order_destroy(output_order);
	test_write(control, "],\"windows\":[");
	bool first = true;
	unsigned stack = 0;
	struct toplevel *toplevel;
	wl_list_for_each(toplevel, &server->toplevels, link) {
		if (!first) test_write(control, ",");
		first = false;
		struct wtwm_frame_geometry geometry;
		struct wtwm_client_identity identity = toplevel_identity(toplevel);
		struct toplevel *parent = test_managed_parent(server, toplevel);
		toplevel_geometry(toplevel, &geometry);
		test_write(control, "{\"id\":%" PRIu64 ",\"title\":",
			toplevel->test_id);
		test_write_json_string(control, toplevel_title(toplevel));
		test_write(control, ",\"app_id\":");
		test_write_json_string(control, toplevel_app_id(toplevel));
		test_write(control, ",\"type\":\"%s\",\"instance\":",
			toplevel->xwayland != NULL ? "x11" : "wayland");
		test_write_json_string(control, identity.resource_name);
		test_write(control, ",\"class\":");
		test_write_json_string(control, identity.resource_class);
		test_write(control,
			",\"x\":%d,\"y\":%d,\"width\":%d,\"height\":%d,"
			"\"border_width\":%d,\"title_bar_height\":%d,\"title_height\":%d,"
			"\"frame_width\":%d,\"frame_height\":%d,"
			"\"outer_width\":%d,\"outer_height\":%d,"
			"\"content_x\":%d,\"content_y\":%d,"
			"\"stack\":%u,\"mapped\":%s,\"placement_pending\":%s,"
			"\"iconified\":%s,\"iconify_by_unmapping\":%s,"
			"\"decorated\":%s,\"auto_raise\":%s,\"active\":%s,\"placement\":",
			toplevel->tree->node.x, toplevel->tree->node.y,
			toplevel->width, toplevel->height,
			geometry.border_width, geometry.title_bar_height, geometry.title_extent,
			geometry.frame_width, geometry.frame_height,
			geometry.outer_width, geometry.outer_height,
			geometry.content_x, geometry.content_y, stack++,
			toplevel->mapped && !toplevel->placement_pending ? "true" : "false",
			toplevel->placement_pending ? "true" : "false",
			toplevel->iconified ? "true" : "false",
			toplevel->iconify_by_unmapping ? "true" : "false",
			toplevel->decorated ? "true" : "false",
			toplevel->auto_raise ? "true" : "false",
			server->focus == toplevel ? "true" : "false");
		test_write_json_string(control,
			wtwm_placement_kind_name(toplevel->placement_kind));
		test_write(control,
			",\"restoration_pending\":%s,\"visible\":%s,\"parent_id\":",
			toplevel->restoration_pending ? "true" : "false",
			test_toplevel_visible(toplevel) ? "true" : "false");
		if (parent == NULL) test_write(control, "null");
		else test_write(control, "%" PRIu64, parent->test_id);
		test_write(control, ",\"zoom\":");
		test_write_json_string(control, test_zoom_name(toplevel->zoom.mode));
		test_write(control, ",\"zoom_saved\":");
		if (!wtwm_action_is_zoom(toplevel->zoom.mode)) {
			test_write(control, "null");
		} else {
			test_write(control,
				"{\"x\":%d,\"y\":%d,\"width\":%d,\"height\":%d}",
				toplevel->zoom.saved.x, toplevel->zoom.saved.y,
				toplevel->zoom.saved.width, toplevel->zoom.saved.height);
		}
		if (toplevel->xwayland != NULL) {
			struct wlr_xwayland_surface *xsurface = toplevel->xwayland;
			xcb_icccm_wm_hints_t *hints = xsurface->hints;
			xcb_size_hints_t *size = xsurface->size_hints;
			uint32_t size_flags = size != NULL ? size->flags : 0;
			test_write(control,
				",\"xid\":%" PRIu32 ",\"parent\":%" PRIu32
				",\"client_x\":%d,\"client_y\":%d,\"original_border_width\":%d"
				",\"supports_delete\":%s,\"urgent\":%s,\"input\":%s,"
				"\"icon_pixmap\":%" PRIu32 ",\"icon_mask\":%" PRIu32
				",\"icon_window\":%" PRIu32 ",\"icon_name\":",
				xsurface->window_id,
				xsurface->parent != NULL ? xsurface->parent->window_id : XCB_WINDOW_NONE,
				xsurface->x, xsurface->y, toplevel->original_client_border,
				xwayland_supports_delete(toplevel) ? "true" : "false",
				hints != NULL &&
					(hints->flags & XCB_ICCCM_WM_HINT_X_URGENCY) != 0 ? "true" : "false",
				hints == NULL || hints->input ? "true" : "false",
				hints != NULL ? hints->icon_pixmap : XCB_PIXMAP_NONE,
				hints != NULL ? hints->icon_mask : XCB_PIXMAP_NONE,
				hints != NULL ? hints->icon_window : XCB_WINDOW_NONE);
			test_write_json_string(control, toplevel->icon_name);
			test_write(control,
				",\"net_wm_icon\":{\"count\":%" PRIu32
				",\"width\":%" PRIu32 ",\"height\":%" PRIu32
				",\"checksum\":%" PRIu32 ",\"truncated\":%s},"
				"\"size_hints\":{\"flags\":%" PRIu32
				",\"min_width\":%d,\"min_height\":%d,"
				"\"max_width\":%d,\"max_height\":%d,"
				"\"base_width\":%d,\"base_height\":%d,"
				"\"width_inc\":%d,\"height_inc\":%d,"
				"\"min_aspect_num\":%d,\"min_aspect_den\":%d,"
				"\"max_aspect_num\":%d,\"max_aspect_den\":%d,"
				"\"gravity\":%" PRIu32 "}",
				toplevel->net_wm_icon_count, toplevel->net_wm_icon_width,
				toplevel->net_wm_icon_height, toplevel->net_wm_icon_checksum,
				toplevel->net_wm_icon_truncated ? "true" : "false",
				size_flags,
				(size_flags & XCB_ICCCM_SIZE_HINT_P_MIN_SIZE) != 0 ?
					size->min_width : 0,
				(size_flags & XCB_ICCCM_SIZE_HINT_P_MIN_SIZE) != 0 ?
					size->min_height : 0,
				(size_flags & XCB_ICCCM_SIZE_HINT_P_MAX_SIZE) != 0 ?
					size->max_width : 0,
				(size_flags & XCB_ICCCM_SIZE_HINT_P_MAX_SIZE) != 0 ?
					size->max_height : 0,
				(size_flags & XCB_ICCCM_SIZE_HINT_BASE_SIZE) != 0 ?
					size->base_width : 0,
				(size_flags & XCB_ICCCM_SIZE_HINT_BASE_SIZE) != 0 ?
					size->base_height : 0,
				(size_flags & XCB_ICCCM_SIZE_HINT_P_RESIZE_INC) != 0 ?
					size->width_inc : 0,
				(size_flags & XCB_ICCCM_SIZE_HINT_P_RESIZE_INC) != 0 ?
					size->height_inc : 0,
				(size_flags & XCB_ICCCM_SIZE_HINT_P_ASPECT) != 0 ?
					size->min_aspect_num : 0,
				(size_flags & XCB_ICCCM_SIZE_HINT_P_ASPECT) != 0 ?
					size->min_aspect_den : 0,
				(size_flags & XCB_ICCCM_SIZE_HINT_P_ASPECT) != 0 ?
					size->max_aspect_num : 0,
				(size_flags & XCB_ICCCM_SIZE_HINT_P_ASPECT) != 0 ?
					size->max_aspect_den : 0,
				(size_flags & XCB_ICCCM_SIZE_HINT_P_WIN_GRAVITY) != 0 ?
					size->win_gravity : 0);
		} else {
			uint32_t flags = 0;
			if (toplevel->xdg->current.min_width > 0 ||
					toplevel->xdg->current.min_height > 0)
				flags |= WTWM_SIZE_HINT_MIN;
			if (toplevel->xdg->current.max_width > 0 ||
					toplevel->xdg->current.max_height > 0)
				flags |= WTWM_SIZE_HINT_MAX;
			test_write(control,
				",\"size_hints\":{\"flags\":%" PRIu32
				",\"min_width\":%d,\"min_height\":%d,"
				"\"max_width\":%d,\"max_height\":%d}",
				flags, toplevel->xdg->current.min_width,
				toplevel->xdg->current.min_height,
				toplevel->xdg->current.max_width,
				toplevel->xdg->current.max_height);
		}
		test_write(control, "}");
	}
	test_write(control, "],\"xwayland_lifecycle\":[");
	first = true;
	wl_list_for_each(toplevel, &server->xwayland_views, xwayland_link) {
		bool has_buffer = toplevel->xwayland->surface != NULL &&
			wlr_surface_has_buffer(toplevel->xwayland->surface);
		/* Newer Xwayland exposes an internal, never-mapped helper surface.
		 * The test-control lifecycle describes client windows wtwm has seen
		 * request mapping, not XWM implementation details. */
		if (!toplevel->xwayland_was_associated ||
				(toplevel->xwayland->override_redirect &&
				!toplevel->xwayland_was_mapped && !toplevel->mapped &&
				!has_buffer))
			continue;
		if (!first) test_write(control, ",");
		first = false;
		test_write(control,
			"{\"xid\":%" PRIu32 ",\"associated\":%s,\"mapped\":%s,"
			"\"has_buffer\":%s,\"override_redirect\":%s}",
			toplevel->xwayland->window_id,
			toplevel->associated ? "true" : "false",
			toplevel->mapped ? "true" : "false",
			has_buffer ? "true" : "false",
			toplevel->xwayland->override_redirect ? "true" : "false");
	}
	test_write(control, "],\"icons\":[");
	first = true;
	wl_list_for_each(toplevel, &server->toplevels, link) {
		if (!toplevel->iconified) continue;
		if (!first) test_write(control, ",");
		first = false;
		test_write_json_string(control, toplevel_title(toplevel));
	}
	test_write(control, "],\"icon_views\":[");
	first = true;
	wl_list_for_each(toplevel, &server->toplevels, link) {
		if (!toplevel->iconified || toplevel->icon_tree == NULL) continue;
		if (!first) test_write(control, ",");
		first = false;
		test_write(control, "{\"title\":");
		test_write_json_string(control, toplevel_title(toplevel));
		test_write(control,
			",\"x\":%d,\"y\":%d,\"width\":%d,\"height\":%d,"
			"\"source\":",
			toplevel->icon_x, toplevel->icon_y,
			toplevel->icon_width, toplevel->icon_height);
		test_write_json_string(control, toplevel->icon_source);
		test_write(control, ",\"region_allocated\":%s}",
			toplevel->icon_region_allocated ? "true" : "false");
	}
	test_write(control, "],\"icon_managers\":[");
	for (size_t i = 0; i < server->icon_managers.manager_count; ++i) {
		const struct wtwm_icon_manager_model *manager =
			&server->icon_managers.managers[i];
		struct icon_manager_view *view = icon_manager_view_for(server,
			manager->identity);
		if (i != 0) test_write(control, ",");
		test_write(control, "{\"id\":%" PRIu64 ",\"name\":",
			manager->identity);
		test_write_json_string(control, manager->label);
		test_write(control,
			",\"visible\":%s,\"sorted\":%s,\"columns\":%zu,"
			"\"rows\":%zu,\"x\":%d,\"y\":%d,\"width\":%d,"
			"\"height\":%d,\"active_entry\":%" PRIu64 ",\"entries\":[",
			manager->visible ? "true" : "false",
			manager->sorted ? "true" : "false", manager->current_columns,
			manager->current_rows, view != NULL ? view->x : 0,
			view != NULL ? view->y : 0, view != NULL ? view->width : 0,
			view != NULL ? view->height : 0,
			manager->selected_entry_identity);
		for (size_t position = 0; position < manager->entry_count; ++position) {
			const struct wtwm_icon_manager_entry *entry =
				wtwm_icon_manager_entry_at(&server->icon_managers,
					manager->identity, position);
			if (position != 0) test_write(control, ",");
			test_write(control, "{\"id\":%" PRIu64 ",\"label\":",
				entry->identity);
			test_write_json_string(control, entry->label);
			test_write(control, ",\"row\":%zu,\"column\":%zu}",
				entry->row, entry->column);
		}
		test_write(control, "]}");
	}
	test_write(control, "],\"override_redirect\":[");
	first = true;
	wl_list_for_each(toplevel, &server->xwayland_views, xwayland_link) {
		if (!toplevel->mapped || !toplevel->xwayland->override_redirect) continue;
		if (!first) test_write(control, ",");
		first = false;
		test_write(control, "{\"xid\":%" PRIu32 ",\"title\":",
			toplevel->xwayland->window_id);
		test_write_json_string(control, toplevel_title(toplevel));
		test_write(control,
			",\"x\":%d,\"y\":%d,\"width\":%d,\"height\":%d,\"mapped\":true}",
			toplevel->tree->node.x, toplevel->tree->node.y,
			toplevel->width, toplevel->height);
	}
	test_write(control, "],\"popups\":[");
	first = true;
	struct popup *popup;
	wl_list_for_each(popup, &server->popups, link) {
		if (!first) test_write(control, ",");
		first = false;
		int x = 0, y = 0;
		bool visible = popup->tree != NULL &&
			wlr_scene_node_coords(&popup->tree->node, &x, &y);
		test_write(control,
			"{\"depth\":%u,\"x\":%d,\"y\":%d,\"width\":%d,\"height\":%d,"
			"\"mapped\":%s,\"visible\":%s}",
			popup->depth, x, y, popup->xdg->current.geometry.width,
			popup->xdg->current.geometry.height,
			popup->mapped ? "true" : "false", visible ? "true" : "false");
	}
	test_write(control, "],\"data_drag\":%s,\"interactive\":%s,\"interaction\":",
		server->seat->drag != NULL ? "true" : "false",
		server->grabbed != NULL ? "true" : "false");
	if (server->grabbed == NULL) {
		test_write(control, "null");
	} else {
		const char *axis = server->interaction.constrained_axis ==
			WTWM_AXIS_HORIZONTAL ? "horizontal" :
			server->interaction.constrained_axis == WTWM_AXIS_VERTICAL ?
			"vertical" : "none";
		const char *intent = server->interaction.intent == INTERACTION_DRAG ? "drag" :
			server->interaction.intent == INTERACTION_MENU_POSITION ? "menu-position" :
			server->interaction.intent == INTERACTION_INITIAL_POSITION ? "placement" :
			server->interaction.intent == INTERACTION_INITIAL_CONFIRM ?
				"placement-confirm" : "placement-resize";
		test_write(control, "{\"window\":");
		test_write_json_string(control, toplevel_title(server->grabbed));
		test_write(control,
			",\"mode\":\"%s\",\"intent\":\"%s\",\"started\":%s,\"moved\":%s,"
			"\"force\":%s,\"opaque\":%s,\"constrained\":%s,"
			"\"axis\":\"%s\",\"edges\":%" PRIu32 ","
			"\"preview\":{\"x\":%d,\"y\":%d,\"width\":%d,"
			"\"height\":%d}}",
			server->cursor_mode == CURSOR_MOVE ? "move" : "resize", intent,
			server->interaction.started ? "true" : "false",
			server->interaction.moved ? "true" : "false",
			server->interaction.force_move ? "true" : "false",
			server->interaction.opaque_move ? "true" : "false",
			server->interaction.constrained_move ? "true" : "false", axis,
			server->interaction.resize_edges,
			server->interaction.preview.x, server->interaction.preview.y,
			server->interaction.preview.width,
			server->interaction.preview.height);
	}
	test_write(control, ",\"deferred_root_action\":%s,\"menu\":",
		server->deferred_root_action_active ? "true" : "false");
	if (server->menu.tree == NULL) {
		test_write(control, "null");
	} else {
		bool pull_right = server->menu.selected >= 0 &&
			(size_t)server->menu.selected < server->menu.definition->item_count &&
			server->menu.definition->items[server->menu.selected].action.type ==
				WTWM_ACTION_MENU;
		test_write(control, "{\"name\":");
		test_write_json_string(control, server->menu.definition->name);
		test_write(control, ",\"parent\":");
		if (server->menu.parent == NULL)
			test_write(control, "null");
		else
			test_write_json_string(control,
				server->menu.parent->definition->name);
		test_write(control,
			",\"x\":%d,\"y\":%d,\"width\":%d,\"height\":%d,"
			"\"row_height\":%d,\"depth\":%u,\"selected\":%d,"
			"\"pull_right\":%s,\"submenu_open\":%s}",
			server->menu.x, server->menu.y, server->menu.width,
			server->menu.height, server->menu.row_height,
			menu_depth(&server->menu), server->menu.selected,
			pull_right ? "true" : "false",
			server->menu.parent != NULL ? "true" : "false");
	}
	test_write(control, "}\n");
}

static bool test_render_stable(struct server *server, unsigned count) {
	if (enabled_output_count(server) == 0) return false;
	for (unsigned i = 0; i < count; ++i) {
		struct output *output;
		wl_list_for_each(output, &server->outputs, link) {
			if (!output->wlr->enabled || !output->in_layout) continue;
			if (!render_output(output)) return false;
		}
	}
	return true;
}

static bool test_capture_ppm(struct server *server, const char *path,
	char *error, size_t error_size) {
	if (enabled_output_count(server) == 0) {
		snprintf(error, error_size, "no output");
		return false;
	}
	struct output *output = NULL, *candidate;
	wl_list_for_each(candidate, &server->outputs, link) {
		if (candidate->wlr->enabled && candidate->in_layout) {
			output = candidate;
			break;
		}
	}
	if (output == NULL) {
		snprintf(error, error_size, "no output");
		return false;
	}
	struct wlr_scene_output *scene_output =
		wlr_scene_get_scene_output(server->scene, output->wlr);
	struct wlr_output_state state;
	wlr_output_state_init(&state);
	char cursor_role[sizeof(server->cursor_role)];
	(void)snprintf(cursor_role, sizeof(cursor_role), "%s", server->cursor_role);
	/* Screenshot contracts compare compositor-owned window pixels.  Exclude the
	 * independently timed software pointer overlay, then restore its role after
	 * the render state has captured immutable output pixels. */
	wlr_cursor_set_buffer(server->cursor, NULL, 0, 0, 1.0f);
	bool built = scene_output != NULL &&
		wlr_scene_output_build_state(scene_output, &state, NULL);
	server->cursor_role[0] = '\0';
	set_cursor_role(server, cursor_role);
	if (!built ||
		state.buffer == NULL) {
		snprintf(error, error_size, "unable to render output");
		wlr_output_state_finish(&state);
		return false;
	}
	void *data = NULL;
	uint32_t format = 0;
	size_t stride = 0;
	if (!wlr_buffer_begin_data_ptr_access(state.buffer,
		WLR_BUFFER_DATA_PTR_ACCESS_READ, &data, &format, &stride)) {
		snprintf(error, error_size, "render buffer is not CPU-readable");
		wlr_output_state_finish(&state);
		return false;
	}
	bool red_first = format == DRM_FORMAT_XBGR8888 || format == DRM_FORMAT_ABGR8888;
	bool blue_first = format == DRM_FORMAT_XRGB8888 || format == DRM_FORMAT_ARGB8888;
	if (!red_first && !blue_first) {
		snprintf(error, error_size, "unsupported pixel format 0x%08x", format);
		wlr_buffer_end_data_ptr_access(state.buffer);
		wlr_output_state_finish(&state);
		return false;
	}
	FILE *stream = fopen(path, "wb");
	if (stream == NULL) {
		snprintf(error, error_size, "%s", strerror(errno));
		wlr_buffer_end_data_ptr_access(state.buffer);
		wlr_output_state_finish(&state);
		return false;
	}
	int width = state.buffer->width;
	int height = state.buffer->height;
	bool ok = fprintf(stream, "P6\n%d %d\n255\n", width, height) > 0;
	for (int y = 0; ok && y < height; ++y) {
		const unsigned char *row = (const unsigned char *)data + (size_t)y * stride;
		for (int x = 0; ok && x < width; ++x) {
			const unsigned char *pixel = row + (size_t)x * 4;
			unsigned char rgb[3];
			if (red_first) {
				rgb[0] = pixel[0]; rgb[1] = pixel[1]; rgb[2] = pixel[2];
			} else {
				rgb[0] = pixel[2]; rgb[1] = pixel[1]; rgb[2] = pixel[0];
			}
			ok = fwrite(rgb, sizeof(rgb), 1, stream) == 1;
		}
	}
	if (fclose(stream) != 0) ok = false;
	wlr_buffer_end_data_ptr_access(state.buffer);
	wlr_output_state_finish(&state);
	if (!ok) snprintf(error, error_size, "failed to write capture");
	return ok;
}

static struct test_input_device *test_input_find(struct test_control *control,
		const char *name) {
	struct test_input_device *device;
	wl_list_for_each(device, &control->input_devices, link)
		if (strcmp(device->name, name) == 0) return device;
	return NULL;
}

static bool test_input_add(struct test_control *control,
		enum wtwm_input_device_type type, const char *name) {
	if (test_input_find(control, name) != NULL) return false;
	struct test_input_device *device = calloc(1, sizeof(*device));
	if (device == NULL) return false;
	device->control = control;
	device->type = type;
	(void)snprintf(device->name, sizeof(device->name), "%s", name);
	static const struct wlr_keyboard_impl keyboard_impl = {
		.name = "wtwm-test-keyboard",
	};
	static const struct wlr_pointer_impl pointer_impl = {
		.name = "wtwm-test-pointer",
	};
	if (type == WTWM_INPUT_DEVICE_KEYBOARD) {
		wlr_keyboard_init(&device->wlr.keyboard, &keyboard_impl, name);
		device->initialized = true;
		if (!new_keyboard(control->server, &device->wlr.keyboard.base, name)) {
			wlr_keyboard_finish(&device->wlr.keyboard);
			free(device);
			return false;
		}
	} else {
		wlr_pointer_init(&device->wlr.pointer, &pointer_impl, name);
		device->initialized = true;
		if (!new_pointer(control->server, &device->wlr.pointer.base, name)) {
			wlr_pointer_finish(&device->wlr.pointer);
			free(device);
			return false;
		}
	}
	wl_list_insert(control->input_devices.prev, &device->link);
	return true;
}

static void test_input_destroy(struct test_input_device *device) {
	struct test_control *control = device->control;
	if (control->legacy_keyboard == device) control->legacy_keyboard = NULL;
	if (control->legacy_pointer == device) control->legacy_pointer = NULL;
	wl_list_remove(&device->link);
	if (device->initialized) {
		if (device->type == WTWM_INPUT_DEVICE_KEYBOARD)
			wlr_keyboard_finish(&device->wlr.keyboard);
		else wlr_pointer_finish(&device->wlr.pointer);
	}
	free(device);
}

static bool test_input_clear(struct test_control *control) {
	struct server *server = control->server;
	if (!server->shutting_down && server->input_plan != NULL) {
		sync_input_context(server);
		wtwm_input_hotplug_plan_init(server->input_plan);
		if (!wtwm_input_hotplug_plan_clear(&server->input,
				server->input_plan) ||
				!apply_input_plan(server, server->input_plan)) return false;
	}
	control->clearing_inputs = true;
	struct test_input_device *device, *temporary;
	wl_list_for_each_safe(device, temporary, &control->input_devices, link)
		test_input_destroy(device);
	control->clearing_inputs = false;
	return true;
}

static bool test_pointer(struct test_input_device *device, double x, double y) {
	if (device == NULL || device->type != WTWM_INPUT_DEVICE_POINTER) return false;
	struct server *server = device->control->server;
	wlr_cursor_warp_closest(server->cursor, NULL, x, y);
	struct pointer *pointer = pointer_for_wlr(server, &device->wlr.pointer);
	if (pointer == NULL || !plan_pointer_motion(server, pointer->input_ordinal))
		return false;
	process_cursor_motion(server, ++device->control->input_time_ms);
	return true;
}

static struct output *test_output_by_name(struct server *server,
		const char *name) {
	struct output *output;
	wl_list_for_each(output, &server->outputs, link) {
		if (strcmp(output->identity.name, name) == 0) return output;
	}
	return NULL;
}

static enum wl_output_transform test_output_transform(
		enum wtwm_test_output_transform transform) {
	switch (transform) {
	case WTWM_TEST_TRANSFORM_NORMAL: return WL_OUTPUT_TRANSFORM_NORMAL;
	case WTWM_TEST_TRANSFORM_90: return WL_OUTPUT_TRANSFORM_90;
	case WTWM_TEST_TRANSFORM_180: return WL_OUTPUT_TRANSFORM_180;
	case WTWM_TEST_TRANSFORM_270: return WL_OUTPUT_TRANSFORM_270;
	case WTWM_TEST_TRANSFORM_FLIPPED: return WL_OUTPUT_TRANSFORM_FLIPPED;
	case WTWM_TEST_TRANSFORM_FLIPPED_90: return WL_OUTPUT_TRANSFORM_FLIPPED_90;
	case WTWM_TEST_TRANSFORM_FLIPPED_180: return WL_OUTPUT_TRANSFORM_FLIPPED_180;
	case WTWM_TEST_TRANSFORM_FLIPPED_270: return WL_OUTPUT_TRANSFORM_FLIPPED_270;
	}
	return WL_OUTPUT_TRANSFORM_NORMAL;
}

static void test_execute(struct test_control *control,
	const struct wtwm_test_command *command) {
	struct server *server = control->server;
	switch (command->type) {
	case WTWM_TEST_COMMAND_PING:
		test_write(control, "OK WTWM_TEST_CONTROL 1\n");
		break;
	case WTWM_TEST_COMMAND_OUTPUT: {
		if (!wlr_backend_is_headless(server->backend)) {
			test_write(control, "ERROR OUTPUT requires the headless backend\n");
			break;
		}
		if (command->output_operation == WTWM_TEST_OUTPUT_ADD) {
			struct wlr_output *wlr_output = wlr_headless_add_output(server->backend,
				(unsigned)command->first, (unsigned)command->second);
			struct output *output = wlr_output != NULL ?
				test_output_by_name(server, wlr_output->name) : NULL;
			if (output == NULL)
				test_write(control, "ERROR unable to create output\n");
			else
				test_write(control, "OK OUTPUT %s %d %d\n", wlr_output->name,
					command->first, command->second);
			break;
		}
		struct output *output = test_output_by_name(server, command->output_name);
		if (output == NULL) {
			test_write(control, "ERROR OUTPUT unknown output: %s\n",
				command->output_name);
			break;
		}
		if (command->output_operation == WTWM_TEST_OUTPUT_DESTROY) {
			wlr_output_destroy(output->wlr);
			test_write(control, "OK OUTPUT DESTROY %s\n", command->output_name);
			break;
		}
		if (command->output_operation == WTWM_TEST_OUTPUT_ENABLE ||
				command->output_operation == WTWM_TEST_OUTPUT_DISABLE) {
			bool enable = command->output_operation == WTWM_TEST_OUTPUT_ENABLE;
			struct wlr_output_state state;
			wlr_output_state_init(&state);
			wlr_output_state_set_enabled(&state, enable);
			bool committed = commit_output_state(output, &state);
			wlr_output_state_finish(&state);
			if (!committed) {
				test_write(control, "ERROR OUTPUT %s failed: %s\n",
					enable ? "ENABLE" : "DISABLE", command->output_name);
			} else {
				test_write(control, "OK OUTPUT %s %s\n",
					enable ? "ENABLE" : "DISABLE", command->output_name);
			}
			break;
		}
		if (command->output_operation == WTWM_TEST_OUTPUT_MODE) {
			if (!output->wlr->enabled) {
				test_write(control,
					"ERROR OUTPUT MODE requires enabled output: %s\n",
					command->output_name);
				break;
			}
			struct wlr_output_state state;
			wlr_output_state_init(&state);
			wlr_output_state_set_custom_mode(&state, command->first,
				command->second, command->third);
			bool committed = commit_output_state(output, &state);
			wlr_output_state_finish(&state);
			if (!committed) {
				test_write(control, "ERROR OUTPUT MODE failed: %s\n",
					command->output_name);
			} else {
				test_write(control, "OK OUTPUT MODE %s %d %d %d\n",
					command->output_name, command->first, command->second,
					command->third);
			}
			break;
		}
		if (command->output_operation == WTWM_TEST_OUTPUT_SCALE) {
			struct wlr_output_state state;
			wlr_output_state_init(&state);
			wlr_output_state_set_scale(&state, (float)command->x);
			bool committed = commit_output_state(output, &state);
			wlr_output_state_finish(&state);
			if (!committed) {
				test_write(control, "ERROR OUTPUT SCALE failed: %s\n",
					command->output_name);
			} else {
				test_write(control, "OK OUTPUT SCALE %s %.3f\n",
					command->output_name, command->x);
			}
			break;
		}
		if (command->output_operation == WTWM_TEST_OUTPUT_TRANSFORM) {
			enum wl_output_transform transform =
				test_output_transform(command->output_transform);
			struct wlr_output_state state;
			wlr_output_state_init(&state);
			wlr_output_state_set_transform(&state, transform);
			bool committed = commit_output_state(output, &state);
			wlr_output_state_finish(&state);
			if (!committed) {
				test_write(control, "ERROR OUTPUT TRANSFORM failed: %s\n",
					command->output_name);
			} else {
				test_write(control, "OK OUTPUT TRANSFORM %s %s\n",
					command->output_name,
					test_output_transform_name(transform));
			}
			break;
		}
		if (command->output_operation == WTWM_TEST_OUTPUT_POSITION) {
			if (!output->wlr->enabled || !output->in_layout) {
				test_write(control,
					"ERROR OUTPUT POSITION requires enabled output: %s\n",
					command->output_name);
				break;
			}
			struct wlr_output_layout_output *before =
				wlr_output_layout_get(server->output_layout, output->wlr);
			int old_x = before->x, old_y = before->y;
			bool old_auto = before->auto_configured;
			if (!begin_output_topology_mutation(server)) {
				finish_output_topology_mutation(server, false);
				test_write(control,
					"ERROR OUTPUT POSITION failed: %s\n",
					command->output_name);
				break;
			}
			struct wlr_output_layout_output *positioned = command->output_auto ?
				wlr_output_layout_add_auto(server->output_layout, output->wlr) :
				wlr_output_layout_add(server->output_layout, output->wlr,
					command->first, command->second);
			bool changed = positioned != NULL &&
				(positioned->x != old_x || positioned->y != old_y ||
				positioned->auto_configured != old_auto);
			if (positioned != NULL) {
				output->layout_position_known = true;
				output->layout_auto = positioned->auto_configured;
				output->layout_x = positioned->x;
				output->layout_y = positioned->y;
			}
			finish_output_topology_mutation(server, changed);
			if (positioned == NULL) {
				test_write(control, "ERROR OUTPUT POSITION failed: %s\n",
					command->output_name);
			} else if (command->output_auto) {
				test_write(control, "OK OUTPUT POSITION %s AUTO\n",
					command->output_name);
			} else {
				test_write(control, "OK OUTPUT POSITION %s %d %d\n",
					command->output_name, command->first, command->second);
			}
			break;
		}
		test_write(control, "ERROR unsupported OUTPUT operation\n");
		break;
	}
	case WTWM_TEST_COMMAND_INPUT: {
		if (command->input_operation == WTWM_TEST_INPUT_CLEAR) {
			if (!test_input_clear(control))
				test_write(control, "ERROR INPUT CLEAR failed\n");
			else test_write(control, "OK INPUT CLEAR\n");
			break;
		}
		struct test_input_device *device =
			test_input_find(control, command->input_name);
		if (command->input_operation == WTWM_TEST_INPUT_ADD) {
			if (device != NULL) {
				test_write(control, "ERROR INPUT duplicate device: %s\n",
					command->input_name);
				break;
			}
			enum wtwm_input_device_type type =
				command->input_device_type == WTWM_TEST_INPUT_DEVICE_KEYBOARD ?
					WTWM_INPUT_DEVICE_KEYBOARD : WTWM_INPUT_DEVICE_POINTER;
			if (!test_input_add(control, type, command->input_name)) {
				test_write(control, "ERROR INPUT unable to add device: %s\n",
					command->input_name);
			} else {
				test_write(control, "OK INPUT ADD %s %s\n",
					type == WTWM_INPUT_DEVICE_KEYBOARD ? "KEYBOARD" : "POINTER",
					command->input_name);
			}
			break;
		}
		if (device == NULL) {
			test_write(control, "ERROR INPUT unknown device: %s\n",
				command->input_name);
			break;
		}
		if (command->input_operation == WTWM_TEST_INPUT_REMOVE) {
			test_input_destroy(device);
			test_write(control, "OK INPUT REMOVE %s\n", command->input_name);
			break;
		}
		if (command->input_operation == WTWM_TEST_INPUT_KEY) {
			if (device->type != WTWM_INPUT_DEVICE_KEYBOARD) {
				test_write(control, "ERROR INPUT KEY requires keyboard: %s\n",
					command->input_name);
				break;
			}
			struct wlr_keyboard_key_event event = {
				.time_msec = ++control->input_time_ms,
				.keycode = command->code,
				.update_state = true,
				.state = command->pressed ? WL_KEYBOARD_KEY_STATE_PRESSED :
					WL_KEYBOARD_KEY_STATE_RELEASED,
			};
			wlr_keyboard_notify_key(&device->wlr.keyboard, &event);
			test_trace_input_snapshot(server, "input-key");
			test_write(control, "OK INPUT KEY %s %u %s\n",
				command->input_name, command->code,
				command->pressed ? "press" : "release");
			break;
		}
		if (command->input_operation == WTWM_TEST_INPUT_POINTER) {
			if (device->type != WTWM_INPUT_DEVICE_POINTER) {
				test_write(control,
					"ERROR INPUT POINTER requires pointer: %s\n",
					command->input_name);
				break;
			}
			if (!test_pointer(device, command->x, command->y)) {
				test_write(control, "ERROR INPUT POINTER failed: %s\n",
					command->input_name);
				break;
			}
			test_trace_input_snapshot(server, "input-pointer");
			test_write(control, "OK INPUT POINTER %s %.3f %.3f\n",
				command->input_name, server->cursor->x, server->cursor->y);
			break;
		}
		if (device->type != WTWM_INPUT_DEVICE_POINTER) {
			test_write(control, "ERROR INPUT BUTTON requires pointer: %s\n",
				command->input_name);
			break;
		}
		struct wlr_pointer_button_event event = {
			.pointer = &device->wlr.pointer,
			.time_msec = ++control->input_time_ms,
			.button = command->code,
			.state = command->pressed ? WL_POINTER_BUTTON_STATE_PRESSED :
				WL_POINTER_BUTTON_STATE_RELEASED,
		};
		cursor_button(&server->cursor_button, &event);
		wlr_seat_pointer_notify_frame(server->seat);
		test_trace_input_snapshot(server, "input-button");
		test_write(control, "OK INPUT BUTTON %s %u %s\n",
			command->input_name, command->code,
			command->pressed ? "press" : "release");
		break;
	}
	case WTWM_TEST_COMMAND_POINTER:
	case WTWM_TEST_COMMAND_SET_CURSOR: {
		struct test_input_device *legacy_pointer = control->legacy_pointer;
		if (legacy_pointer == NULL)
			legacy_pointer = test_input_find(control, "TEST-POINTER-0");
		if (!test_pointer(legacy_pointer, command->x, command->y)) {
			test_write(control, "ERROR legacy pointer is unavailable\n");
			break;
		}
		test_trace_input_snapshot(server, "pointer");
		test_write(control, "OK CURSOR %.3f %.3f\n", server->cursor->x, server->cursor->y);
		break;
	}
	case WTWM_TEST_COMMAND_BUTTON: {
		struct test_input_device *legacy_pointer = control->legacy_pointer;
		if (legacy_pointer == NULL)
			legacy_pointer = test_input_find(control, "TEST-POINTER-0");
		if (legacy_pointer == NULL) {
			test_write(control, "ERROR legacy pointer is unavailable\n");
			break;
		}
		struct wlr_pointer_button_event event = {
			.pointer = &legacy_pointer->wlr.pointer,
			.time_msec = ++control->input_time_ms,
			.button = command->code,
			.state = command->pressed ? WL_POINTER_BUTTON_STATE_PRESSED :
				WL_POINTER_BUTTON_STATE_RELEASED,
		};
		cursor_button(&server->cursor_button, &event);
		wlr_seat_pointer_notify_frame(server->seat);
		test_trace_input_snapshot(server, "button");
		test_write(control, "OK BUTTON %u %s\n", command->code,
			command->pressed ? "press" : "release");
		break;
	}
	case WTWM_TEST_COMMAND_KEY: {
		struct test_input_device *legacy_keyboard = control->legacy_keyboard;
		if (legacy_keyboard == NULL)
			legacy_keyboard = test_input_find(control, "TEST-KEYBOARD-0");
		if (legacy_keyboard == NULL) {
			test_write(control, "ERROR legacy keyboard is unavailable\n");
			break;
		}
		struct wlr_keyboard_key_event event = {
			.time_msec = ++control->input_time_ms,
			.keycode = command->code,
			.update_state = true,
			.state = command->pressed ? WL_KEYBOARD_KEY_STATE_PRESSED :
				WL_KEYBOARD_KEY_STATE_RELEASED,
		};
		wlr_keyboard_notify_key(&legacy_keyboard->wlr.keyboard, &event);
		test_trace_input_snapshot(server, "key");
		test_write(control, "OK KEY %u %s\n", command->code,
			command->pressed ? "press" : "release");
		break;
	}
	case WTWM_TEST_COMMAND_STATE:
		test_write_state(control);
		break;
	case WTWM_TEST_COMMAND_DUMP:
		test_write_diagnostic_dump(control, (size_t)command->first);
		break;
	case WTWM_TEST_COMMAND_TRACE:
		if (command->first != 0) {
			test_trace_clear(control);
			test_write(control, "OK TRACE CLEAR\n");
		} else {
			test_write_trace(control);
		}
		break;
	case WTWM_TEST_COMMAND_WAIT:
		if (!test_render_stable(server, (unsigned)command->first))
			test_write(control, "ERROR unable to render stable frame\n");
		else test_write(control, "OK FRAME %" PRIu64 "\n", server->frame_sequence);
		break;
	case WTWM_TEST_COMMAND_CAPTURE: {
		char error[256];
		if (!test_capture_ppm(server, command->text, error, sizeof(error)))
			test_write(control, "ERROR %s\n", error);
		else test_write(control, "OK CAPTURE %s\n", command->text);
		break;
	}
	case WTWM_TEST_COMMAND_SET_ANIMATION_MS:
		control->animation_ms = (unsigned)command->first;
		test_write(control, "OK ANIMATION_MS %u\n", control->animation_ms);
		break;
	case WTWM_TEST_COMMAND_SET_PLACEMENT_SEED:
		server->placement_index = (unsigned)command->first;
		wtwm_random_placement_seed(&server->random_placement,
			server->placement_index);
		test_write(control, "OK PLACEMENT_SEED %u\n", server->placement_index);
		break;
	case WTWM_TEST_COMMAND_SET_FONT:
		if (strlen(command->text) >= sizeof(server->config.title_font)) {
			test_write(control, "ERROR font description is too long\n");
			break;
		}
		strcpy(server->config.title_font, command->text);
		strcpy(server->config.menu_font, command->text);
		strcpy(server->config.icon_font, command->text);
		hide_menu(server);
		struct toplevel *toplevel;
		wl_list_for_each(toplevel, &server->toplevels, link) {
			update_title_text(toplevel);
			update_decoration(toplevel);
		}
		test_write(control, "OK FONT %s\n", command->text);
		break;
	case WTWM_TEST_COMMAND_QUIT:
		test_write(control, "OK QUIT\n");
		wl_display_terminate(server->display);
		break;
	}
}

static void test_close_client(struct test_control *control) {
	if (control->client_source != NULL) {
		wl_event_source_remove(control->client_source);
		control->client_source = NULL;
	}
	if (control->client_fd >= 0) close(control->client_fd);
	control->client_fd = -1;
	control->input_length = 0;
}

static int test_client_ready(int fd, uint32_t mask, void *data) {
	struct test_control *control = data;
	if (mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR)) {
		test_close_client(control);
		return 0;
	}
	ssize_t count = read(fd, control->input + control->input_length,
		sizeof(control->input) - control->input_length - 1);
	if (count <= 0) {
		test_close_client(control);
		return 0;
	}
	control->input_length += (size_t)count;
	control->input[control->input_length] = '\0';
	char *line = control->input;
	char *newline;
	while ((newline = strchr(line, '\n')) != NULL) {
		*newline = '\0';
		struct wtwm_test_command command;
		char error[256];
		if (!wtwm_test_command_parse(line, &command, error, sizeof(error)))
			test_write(control, "ERROR %s\n", error);
		else test_execute(control, &command);
		line = newline + 1;
	}
	control->input_length = strlen(line);
	memmove(control->input, line, control->input_length + 1);
	if (control->input_length == sizeof(control->input) - 1) {
		test_write(control, "ERROR command is too long\n");
		control->input_length = 0;
	}
	return 0;
}

static int test_accept_client(int fd, uint32_t mask, void *data) {
	(void)mask;
	struct test_control *control = data;
	int client = accept(fd, NULL, NULL);
	if (client < 0) return 0;
	(void)fcntl(client, F_SETFD, FD_CLOEXEC);
	if (control->client_fd >= 0) {
		(void)dprintf(client, "ERROR another control client is active\n");
		close(client);
		return 0;
	}
	control->client_fd = client;
	control->client_source = wl_event_loop_add_fd(
		wl_display_get_event_loop(control->server->display), client,
		WL_EVENT_READABLE, test_client_ready, control);
	if (control->client_source == NULL) {
		test_close_client(control);
		return 0;
	}
	test_write(control, "OK WTWM_TEST_CONTROL 1\n");
	return 0;
}

static bool test_control_start(struct server *server, const char *path) {
	struct test_control *control = &server->test_control;
	control->server = server;
	if (strlen(path) >= sizeof(control->path)) {
		wlr_log(WLR_ERROR, "%s", "test control path is too long");
		return false;
	}
	strcpy(control->path, path);
	control->listen_fd = socket(AF_UNIX, SOCK_STREAM, 0);
	if (control->listen_fd < 0) return false;
	(void)fcntl(control->listen_fd, F_SETFD, FD_CLOEXEC);
	struct sockaddr_un address = {.sun_family = AF_UNIX};
	strcpy(address.sun_path, path);
	unlink(path);
	if (bind(control->listen_fd, (struct sockaddr *)&address, sizeof(address)) < 0 ||
		listen(control->listen_fd, 1) < 0) {
		close(control->listen_fd);
		control->listen_fd = -1;
		unlink(path);
		return false;
	}
	control->listen_source = wl_event_loop_add_fd(
		wl_display_get_event_loop(server->display), control->listen_fd,
		WL_EVENT_READABLE, test_accept_client, control);
	if (control->listen_source == NULL) {
		close(control->listen_fd);
		control->listen_fd = -1;
		unlink(path);
		return false;
	}
	return true;
}

static void test_control_finish(struct server *server) {
	struct test_control *control = &server->test_control;
	test_close_client(control);
	if (control->listen_source != NULL) wl_event_source_remove(control->listen_source);
	if (control->listen_fd >= 0) close(control->listen_fd);
	if (control->path[0] != '\0') unlink(control->path);
	(void)test_input_clear(control);
	free(control->trace_events);
	control->trace_events = NULL;
}
#endif

static void initialize_session_state(struct server *server) {
	server->session_state.focus_root = true;
	char error[512];
	enum wtwm_session_result result = wtwm_session_state_default_path(
		&server->session_state_path, error, sizeof(error));
	if (result != WTWM_SESSION_OK) {
		wlr_log(WLR_ERROR, "session state is unavailable: %s", error);
		return;
	}
	if (!server->config.restart_previous_state) return;
	result = wtwm_session_state_load(server->session_state_path,
		&server->session_state, error, sizeof(error));
	if (result != WTWM_SESSION_OK) {
		wlr_log(WLR_ERROR,
			"RestartPreviousState rejected saved state and will start clean: %s",
			error);
	} else if (server->session_state.record_count != 0) {
		wlr_log(WLR_INFO, "loaded %zu compositor session records from %s",
			server->session_state.record_count, server->session_state_path);
	}
}

static void finish_session_state(struct server *server) {
	wtwm_session_state_finish(&server->session_state);
	free(server->session_state_path);
	server->session_state_path = NULL;
}

static int session_signal(int signal_number, void *data) {
	struct server *server = data;
	wlr_log(WLR_INFO, "received signal %d; ending the session", signal_number);
	wl_display_terminate(server->display);
	return 0;
}

static bool initialize_session_signals(struct server *server) {
	static const int signals[WTWM_SESSION_SIGNAL_COUNT] = {
		SIGINT, SIGHUP, SIGQUIT, SIGTERM,
	};
	struct wl_event_loop *loop = wl_display_get_event_loop(server->display);
	for (size_t index = 0; index < WTWM_SESSION_SIGNAL_COUNT; ++index) {
		server->session_signals[index] = wl_event_loop_add_signal(
			loop, signals[index], session_signal, server);
		if (server->session_signals[index] == NULL) {
			wlr_log_errno(WLR_ERROR, "failed to register signal %d", signals[index]);
			return false;
		}
	}
	return true;
}

static void finish_session_signals(struct server *server) {
	for (size_t index = 0; index < WTWM_SESSION_SIGNAL_COUNT; ++index) {
		if (server->session_signals[index] == NULL) continue;
		wl_event_source_remove(server->session_signals[index]);
		server->session_signals[index] = NULL;
	}
}

enum {
	DIAGNOSTIC_MAX_OUTPUTS = 64,
	DIAGNOSTIC_MAX_WINDOWS = 256,
	DIAGNOSTIC_STRING_MAX = 256,
};

static void diagnostic_json_string(FILE *stream, const char *value) {
	if (value == NULL) value = "";
	fputc('"', stream);
	size_t length = strnlen(value, DIAGNOSTIC_STRING_MAX + 1);
	bool truncated = length > DIAGNOSTIC_STRING_MAX;
	if (truncated) length = DIAGNOSTIC_STRING_MAX;
	for (size_t index = 0; index < length; ++index) {
		unsigned char byte = (unsigned char)value[index];
		switch (byte) {
		case '\\': fputs("\\\\", stream); break;
		case '"': fputs("\\\"", stream); break;
		case '\n': fputs("\\n", stream); break;
		case '\r': fputs("\\r", stream); break;
		case '\t': fputs("\\t", stream); break;
		default:
			if (byte < 0x20 || byte >= 0x7f)
				fprintf(stream, "\\u%04x", byte);
			else fputc(byte, stream);
			break;
		}
	}
	if (truncated) fputs("...", stream);
	fputc('"', stream);
}

static bool write_diagnostic_state(struct server *server) {
	int flags = O_WRONLY | O_CREAT | O_CLOEXEC | O_NONBLOCK;
#ifdef O_NOFOLLOW
	flags |= O_NOFOLLOW;
#endif
	int fd = open(server->diagnostic_dump_path, flags, 0600);
	if (fd < 0) return false;
	struct stat status;
	if (fstat(fd, &status) < 0) {
		int saved_errno = errno;
		close(fd);
		errno = saved_errno;
		return false;
	}
	if (!S_ISREG(status.st_mode)) {
		close(fd);
		errno = EINVAL;
		return false;
	}
	if (fchmod(fd, S_IRUSR | S_IWUSR) < 0 || ftruncate(fd, 0) < 0 ||
			lseek(fd, 0, SEEK_SET) < 0) {
		int saved_errno = errno;
		close(fd);
		errno = saved_errno;
		return false;
	}
	FILE *stream = fdopen(fd, "w");
	if (stream == NULL) {
		close(fd);
		return false;
	}

	size_t output_count = 0;
	struct output *output;
	wl_list_for_each(output, &server->outputs, link) ++output_count;
	size_t window_count = 0;
	struct toplevel *toplevel;
	wl_list_for_each(toplevel, &server->toplevels, link) ++window_count;
	size_t popup_count = 0;
	struct popup *popup;
	wl_list_for_each(popup, &server->popups, link) ++popup_count;

	fprintf(stream,
		"{\"schema\":\"wtwm-diagnostic-v1\",\"frame\":%" PRIu64
		",\"topology_epoch\":%" PRIu64 ",\"focus_root\":%s,"
		"\"cursor\":{\"x\":%.17e,\"y\":%.17e},"
		"\"counts\":{\"outputs\":%zu,\"windows\":%zu,\"popups\":%zu,"
		"\"inputs\":%zu},\"outputs\":[",
		server->frame_sequence, server->topology_epoch,
		server->focus_root ? "true" : "false",
		server->cursor != NULL ? server->cursor->x : 0.0,
		server->cursor != NULL ? server->cursor->y : 0.0,
		output_count, window_count, popup_count, server->input.device_count);

	size_t emitted_outputs = 0;
	wl_list_for_each(output, &server->outputs, link) {
		if (emitted_outputs == DIAGNOSTIC_MAX_OUTPUTS) break;
		if (emitted_outputs != 0) fputc(',', stream);
		fputs("{\"name\":", stream);
		diagnostic_json_string(stream, output->identity.name);
		fprintf(stream,
			",\"enabled\":%s,\"in_layout\":%s,\"width\":%d,\"height\":%d}",
			output->wlr->enabled ? "true" : "false",
			output->in_layout ? "true" : "false",
			output->wlr->width, output->wlr->height);
		++emitted_outputs;
	}
	fprintf(stream,
		"],\"outputs_truncated\":%s,\"windows\":[",
		emitted_outputs < output_count ? "true" : "false");

	size_t emitted_windows = 0;
	wl_list_for_each(toplevel, &server->toplevels, link) {
		if (emitted_windows == DIAGNOSTIC_MAX_WINDOWS) break;
		if (emitted_windows != 0) fputc(',', stream);
		fputs("{\"protocol\":", stream);
		diagnostic_json_string(stream, toplevel_protocol_name(toplevel));
		fputs(",\"title\":", stream);
		diagnostic_json_string(stream, toplevel_title(toplevel));
		fprintf(stream,
			",\"mapped\":%s,\"iconified\":%s,\"focused\":%s,"
			"\"x\":%d,\"y\":%d,\"width\":%d,\"height\":%d}",
			toplevel->mapped ? "true" : "false",
			toplevel->iconified ? "true" : "false",
			server->focus == toplevel ? "true" : "false",
			toplevel->tree != NULL ? toplevel->tree->node.x : toplevel->frame_x,
			toplevel->tree != NULL ? toplevel->tree->node.y : toplevel->frame_y,
			toplevel->width, toplevel->height);
		++emitted_windows;
	}
	fprintf(stream,
		"],\"windows_truncated\":%s}\n",
		emitted_windows < window_count ? "true" : "false");
	bool ok = !ferror(stream);
	if (fclose(stream) != 0) ok = false;
	return ok;
}

static int diagnostic_dump_signal(int signal_number, void *data) {
	struct server *server = data;
	if (write_diagnostic_state(server)) {
		wlr_log(WLR_INFO,
			"event=diagnostic_dump outcome=written signal=%d "
			"max_outputs=%d max_windows=%d",
			signal_number,
			DIAGNOSTIC_MAX_OUTPUTS, DIAGNOSTIC_MAX_WINDOWS);
	} else {
		wlr_log_errno(WLR_ERROR,
			"event=diagnostic_dump outcome=failed signal=%d",
			signal_number);
	}
	return 0;
}

static bool initialize_diagnostic_signal(struct server *server) {
	if (server->diagnostic_dump_path == NULL) return true;
	server->diagnostic_signal = wl_event_loop_add_signal(
		wl_display_get_event_loop(server->display), SIGUSR2,
		diagnostic_dump_signal, server);
	if (server->diagnostic_signal == NULL)
		wlr_log_errno(WLR_ERROR, "%s",
			"failed to register diagnostic dump signal");
	return server->diagnostic_signal != NULL;
}

static void finish_diagnostic_signal(struct server *server) {
	if (server->diagnostic_signal == NULL) return;
	wl_event_source_remove(server->diagnostic_signal);
	server->diagnostic_signal = NULL;
}

static void usage(FILE *stream, const char *program) {
	fprintf(stream, "usage: %s [-d] [-f twmrc] [-s startup-command]"
		" [--visual-mode color|grayscale|monochrome]"
		" [--diagnostic-dump path]", program);
#ifdef WTWM_TEST_CONTROL
	fprintf(stream, " [--test-control path] [--test-socket name]"
		" [--test-backend auto|headless|wayland]");
#endif
	fprintf(stream, "\n");
}

int main(int argc, char **argv) {
	const char *config_path = NULL;
	const char *startup = NULL;
	const char *visual_mode = "color";
	const char *diagnostic_dump_path = NULL;
	enum {
		OPTION_VISUAL_MODE = 256,
		OPTION_DIAGNOSTIC_DUMP,
		OPTION_TEST_CONTROL,
		OPTION_TEST_SOCKET,
		OPTION_TEST_BACKEND,
	};
#ifdef WTWM_TEST_CONTROL
	const char *test_control_path = NULL;
	const char *test_socket = NULL;
	const char *test_backend = "auto";
	static const struct option options[] = {
		{"debug", no_argument, NULL, 'd'},
		{"config", required_argument, NULL, 'f'},
		{"help", no_argument, NULL, 'h'},
		{"startup", required_argument, NULL, 's'},
		{"visual-mode", required_argument, NULL, OPTION_VISUAL_MODE},
		{"diagnostic-dump", required_argument, NULL, OPTION_DIAGNOSTIC_DUMP},
		{"test-control", required_argument, NULL, OPTION_TEST_CONTROL},
		{"test-socket", required_argument, NULL, OPTION_TEST_SOCKET},
		{"test-backend", required_argument, NULL, OPTION_TEST_BACKEND},
		{NULL, 0, NULL, 0},
	};
#else
	static const struct option options[] = {
		{"debug", no_argument, NULL, 'd'},
		{"config", required_argument, NULL, 'f'},
		{"help", no_argument, NULL, 'h'},
		{"startup", required_argument, NULL, 's'},
		{"visual-mode", required_argument, NULL, OPTION_VISUAL_MODE},
		{"diagnostic-dump", required_argument, NULL, OPTION_DIAGNOSTIC_DUMP},
		{NULL, 0, NULL, 0},
	};
#endif
	enum wlr_log_importance log_level = WLR_INFO;
	int option;
	while ((option = getopt_long(argc, argv, "df:hs:", options, NULL)) != -1) {
		switch (option) {
		case 'd': log_level = WLR_DEBUG; break;
		case 'f': config_path = optarg; break;
		case 's': startup = optarg; break;
		case 'h': usage(stdout, argv[0]); return 0;
		case OPTION_VISUAL_MODE: visual_mode = optarg; break;
		case OPTION_DIAGNOSTIC_DUMP: diagnostic_dump_path = optarg; break;
#ifdef WTWM_TEST_CONTROL
		case OPTION_TEST_CONTROL: test_control_path = optarg; break;
		case OPTION_TEST_SOCKET: test_socket = optarg; break;
		case OPTION_TEST_BACKEND: test_backend = optarg; break;
#endif
		default: usage(stderr, argv[0]); return 2;
		}
	}
	if (strcmp(visual_mode, "color") != 0 &&
			strcmp(visual_mode, "grayscale") != 0 &&
			strcmp(visual_mode, "monochrome") != 0) {
		fprintf(stderr, "wtwm: invalid visual mode: %s\n", visual_mode);
		return 2;
	}
#ifdef WTWM_TEST_CONTROL
	if (strcmp(test_backend, "auto") != 0 && strcmp(test_backend, "headless") != 0 &&
		strcmp(test_backend, "wayland") != 0) {
		fprintf(stderr, "wtwm: invalid test backend: %s\n", test_backend);
		return 2;
	}
#endif
	wlr_log_init(log_level, NULL);
	if (signal(SIGCHLD, SIG_DFL) == SIG_ERR) {
		wlr_log_errno(WLR_ERROR, "%s", "failed to restore SIGCHLD handling");
		return 1;
	}
	if (signal(SIGPIPE, SIG_IGN) == SIG_ERR) {
		wlr_log_errno(WLR_ERROR, "%s", "failed to ignore SIGPIPE");
		return 1;
	}
	struct server server = {0};
	server.program_name = argv[0];
	server.config_path = config_path;
	server.diagnostic_dump_path = diagnostic_dump_path;
	wtwm_action_screen_warp_init(&server.screen_warp);
	server.color_mode = strcmp(visual_mode, "monochrome") == 0 ?
		WTWM_COLOR_MODE_MONOCHROME :
		(strcmp(visual_mode, "grayscale") == 0 ? WTWM_COLOR_MODE_GRAYSCALE :
			WTWM_COLOR_MODE_COLOR);
	server.focus_root = true;
	server.pointer_context = 0;
	wtwm_random_placement_init(&server.random_placement);
	wtwm_input_hotplug_state_init(&server.input);
#ifdef WTWM_TEST_CONTROL
	server.test_control.listen_fd = -1;
	server.test_control.client_fd = -1;
	server.test_control.input_time_ms = 1000;
	wl_list_init(&server.test_control.input_devices);
#endif
	wtwm_config_init(&server.config);
	char config_error[1024];
	if (!wtwm_config_load_for_screen(&server.config, config_path, 0,
			config_error, sizeof(config_error))) {
		fprintf(stderr, "wtwm: %s\n", config_error);
		wtwm_config_finish(&server.config);
		return 1;
	}
	if (server.config.warning_count)
		wlr_log(WLR_INFO, "%zu twm directives accepted but not effective; run wtwm-config for details",
			server.config.warning_count);
	initialize_session_state(&server);
	server.display = wl_display_create();
	if (server.display == NULL) goto fail_state;
	if (!initialize_session_signals(&server)) goto fail_display;
	/* Block SIGUSR2 before wlroots can create worker threads. */
	if (!initialize_diagnostic_signal(&server)) goto fail_display;
#ifdef WTWM_TEST_CONTROL
	if (strcmp(test_backend, "headless") == 0) {
		server.backend = wlr_headless_backend_create(
			wl_display_get_event_loop(server.display));
	} else {
		if (strcmp(test_backend, "wayland") == 0)
			setenv("WLR_BACKENDS", "wayland", true);
		server.backend = wlr_backend_autocreate(
			wl_display_get_event_loop(server.display), &server.session);
	}
#else
	server.backend = wlr_backend_autocreate(wl_display_get_event_loop(server.display),
		&server.session);
#endif
	if (server.backend == NULL) goto fail_display;
	server.renderer = wlr_renderer_autocreate(server.backend);
	if (server.renderer == NULL) goto fail_backend;
	wlr_renderer_init_wl_display(server.renderer, server.display);
	server.allocator = wlr_allocator_autocreate(server.backend, server.renderer);
	if (server.allocator == NULL) goto fail_renderer;
	server.compositor = wlr_compositor_create(server.display, 5, server.renderer);
	if (server.compositor == NULL) {
		wlr_allocator_destroy(server.allocator);
		goto fail_renderer;
	}
	wlr_subcompositor_create(server.display);
	wlr_data_device_manager_create(server.display);
	wlr_primary_selection_v1_device_manager_create(server.display);
	server.output_layout = wlr_output_layout_create(server.display);
	wl_list_init(&server.outputs);
	server.output_layout_change.notify = output_layout_change;
	wl_signal_add(&server.output_layout->events.change,
		&server.output_layout_change);
	server.new_output.notify = new_output;
	wl_signal_add(&server.backend->events.new_output, &server.new_output);
	server.scene = wlr_scene_create();
	server.scene_layout = wlr_scene_attach_output_layout(server.scene, server.output_layout);
	server.view_tree = wlr_scene_tree_create(&server.scene->tree);
	server.icon_manager_tree = wlr_scene_tree_create(&server.scene->tree);
	server.overlay_tree = wlr_scene_tree_create(&server.scene->tree);
	server.menu_tree = wlr_scene_tree_create(&server.scene->tree);
	wl_list_init(&server.toplevels);
	wl_list_init(&server.xwayland_views);
	wl_list_init(&server.popups);
	initialize_icon_managers(&server);
	server.xdg_shell = wlr_xdg_shell_create(server.display, 6);
	server.new_toplevel.notify = new_toplevel;
	wl_signal_add(&server.xdg_shell->events.new_toplevel, &server.new_toplevel);
	server.new_popup.notify = new_popup;
	wl_signal_add(&server.xdg_shell->events.new_popup, &server.new_popup);
#if WLR_VERSION_MAJOR > 0 || WLR_VERSION_MINOR >= 21
	/* Keep advertising the protocol version provided by wlroots 0.18-0.20. */
	server.decoration_manager = wlr_xdg_decoration_manager_v1_create(
		server.display, 1);
#else
	server.decoration_manager = wlr_xdg_decoration_manager_v1_create(server.display);
#endif
	server.new_decoration.notify = new_decoration;
	wl_signal_add(&server.decoration_manager->events.new_toplevel_decoration,
		&server.new_decoration);
	server.cursor = wlr_cursor_create();
	wlr_cursor_attach_output_layout(server.cursor, server.output_layout);
	server.cursor_manager = wlr_xcursor_manager_create(NULL, 24);
	set_cursor_role(&server, "Frame");
	server.cursor_motion.notify = cursor_motion;
	wl_signal_add(&server.cursor->events.motion, &server.cursor_motion);
	server.cursor_motion_absolute.notify = cursor_motion_absolute;
	wl_signal_add(&server.cursor->events.motion_absolute, &server.cursor_motion_absolute);
	server.cursor_button.notify = cursor_button;
	wl_signal_add(&server.cursor->events.button, &server.cursor_button);
	server.cursor_axis.notify = cursor_axis;
	wl_signal_add(&server.cursor->events.axis, &server.cursor_axis);
	server.cursor_frame.notify = cursor_frame;
	wl_signal_add(&server.cursor->events.frame, &server.cursor_frame);
	wl_list_init(&server.keyboards);
	wl_list_init(&server.pointers);
	wl_list_init(&server.new_input.link);
	wl_list_init(&server.request_cursor.link);
	wl_list_init(&server.request_selection.link);
	wl_list_init(&server.request_primary_selection.link);
	wl_list_init(&server.request_start_drag.link);
	server.input_plan = calloc(1, sizeof(*server.input_plan));
	if (server.input_plan == NULL) goto fail_runtime;
	server.seat = wlr_seat_create(server.display, "seat0");
	if (server.seat == NULL) goto fail_runtime;
	static const struct wlr_keyboard_impl aggregate_keyboard_impl = {
		.name = "wtwm-aggregate-keyboard",
	};
	wlr_keyboard_init(&server.aggregate_keyboard, &aggregate_keyboard_impl,
		"wtwm-aggregate-keyboard");
	server.aggregate_keyboard_initialized = true;
	if (!configure_keyboard(&server.aggregate_keyboard)) goto fail_runtime;
	wlr_seat_set_keyboard(server.seat, &server.aggregate_keyboard);
	wlr_seat_set_capabilities(server.seat, 0);
	server.new_input.notify = new_input;
	wl_signal_add(&server.backend->events.new_input, &server.new_input);
	server.request_cursor.notify = request_cursor;
	wl_signal_add(&server.seat->events.request_set_cursor, &server.request_cursor);
	server.request_selection.notify = request_selection;
	wl_signal_add(&server.seat->events.request_set_selection, &server.request_selection);
	server.request_primary_selection.notify = request_primary_selection;
	wl_signal_add(&server.seat->events.request_set_primary_selection,
		&server.request_primary_selection);
	server.request_start_drag.notify = request_start_drag;
	wl_signal_add(&server.seat->events.request_start_drag,
		&server.request_start_drag);
#ifdef WTWM_TEST_CONTROL
	server.test_control.server = &server;
	if (!test_input_add(&server.test_control, WTWM_INPUT_DEVICE_KEYBOARD,
			"TEST-KEYBOARD-0") ||
			!test_input_add(&server.test_control, WTWM_INPUT_DEVICE_POINTER,
			"TEST-POINTER-0")) goto fail_runtime;
	server.test_control.legacy_keyboard = test_input_find(&server.test_control,
		"TEST-KEYBOARD-0");
	server.test_control.legacy_pointer = test_input_find(&server.test_control,
		"TEST-POINTER-0");
	const char *socket = test_socket;
	if (socket != NULL && wl_display_add_socket(server.display, socket) < 0) socket = NULL;
	else if (socket == NULL) socket = wl_display_add_socket_auto(server.display);
#else
	const char *socket = wl_display_add_socket_auto(server.display);
#endif
	if (socket == NULL || !wlr_backend_start(server.backend)) goto fail_runtime;
#ifdef WTWM_TEST_CONTROL
	if (test_control_path != NULL && !test_control_start(&server, test_control_path)) {
		wlr_log(WLR_ERROR, "failed to create test control socket at %s: %s",
			test_control_path, strerror(errno));
		goto fail_runtime;
	}
#endif
	setenv("WAYLAND_DISPLAY", socket, true);
	server.startup_command = startup;
	bool xwayland_started = xwayland_start(&server);
	(void)publish_activation_environment(&server);
	if (!xwayland_started) {
		server.startup_command = NULL;
		if (startup != NULL) spawn_command(startup);
	}
	wlr_log(WLR_INFO, "wtwm running on WAYLAND_DISPLAY=%s", socket);
	wl_display_run(server.display);
	server.shutting_down = true;
	finish_diagnostic_signal(&server);
	finish_compositor_reload(&server);
	finish_cut_buffer(&server);
	xwayland_finish(&server);
	wl_display_destroy_clients(server.display);
	detach_runtime_listeners(&server);
#ifdef WTWM_TEST_CONTROL
	test_control_finish(&server);
#endif
	hide_menu(&server);
	finish_icon_animation(&server);
	wtwm_icon_layout_destroy(server.icon_layout);
	free(server.windows_menu.items);
	free(server.windows_menu_targets);
	wlr_scene_node_destroy(&server.scene->tree.node);
	wlr_xcursor_manager_destroy(server.cursor_manager);
	wlr_cursor_destroy(server.cursor);
	if (server.configured_cursor_buffer != NULL)
		wlr_buffer_drop(server.configured_cursor_buffer);
	wlr_allocator_destroy(server.allocator);
	wlr_renderer_destroy(server.renderer);
	wlr_backend_destroy(server.backend);
	finish_input_adapter(&server);
	finish_session_signals(&server);
	wl_display_destroy(server.display);
	restoration_transaction_finish(&server.restoration);
	restoration_output_snapshot_finish(&server.restoration_pending_source);
	finish_session_state(&server);
	wtwm_config_finish(&server.config);
#ifdef WTWM_TEST_CONTROL
	pango_cairo_font_map_set_default(NULL);
	FcFini();
#endif
	return 0;

fail_runtime:
	server.shutting_down = true;
	finish_diagnostic_signal(&server);
	finish_compositor_reload(&server);
	finish_cut_buffer(&server);
	xwayland_finish(&server);
	detach_runtime_listeners(&server);
#ifdef WTWM_TEST_CONTROL
	test_control_finish(&server);
#endif
	hide_menu(&server);
	finish_icon_animation(&server);
	wtwm_icon_layout_destroy(server.icon_layout);
	free(server.windows_menu.items);
	free(server.windows_menu_targets);
	wlr_scene_node_destroy(&server.scene->tree.node);
	wlr_xcursor_manager_destroy(server.cursor_manager);
	wlr_cursor_destroy(server.cursor);
	if (server.configured_cursor_buffer != NULL)
		wlr_buffer_drop(server.configured_cursor_buffer);
	wlr_allocator_destroy(server.allocator);
fail_renderer:
	wlr_renderer_destroy(server.renderer);
fail_backend:
	wlr_backend_destroy(server.backend);
fail_display:
	finish_input_adapter(&server);
	finish_diagnostic_signal(&server);
	finish_session_signals(&server);
	wl_display_destroy(server.display);
fail_state:
	restoration_transaction_finish(&server.restoration);
	restoration_output_snapshot_finish(&server.restoration_pending_source);
	finish_session_state(&server);
	wtwm_config_finish(&server.config);
	return 1;
}
