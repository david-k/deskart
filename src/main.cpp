#include "xcb.hpp"

#include <cassert>
#include <memory>
#include <optional>
#include <print>
#include <stdexcept>
#include <string>
#include <vector>

#include <signal.h>
#include <xcb/xinput.h>
#include <cairo/cairo.h>
#include <cairo/cairo-xcb.h>
#include <pango/pangocairo.h>

//     Goal: Add desktop widgets to i3wm. Here, a desktop widget is a special kind of window that is
//           always below any normal window. Desktop widgets should not be affected by virtual desktops,
//           i.e., they are visible on all virtual desktops.
//
// Approach: Unfortunately, i3wm make this a bit dificult:
//           - Controlling the stacking order of a window via `_NET_WM_STATE_{ABOVE|BELOW}` is not
//             supported (https://github.com/i3/i3/issues/4265)
//           - The same applies to XCB_CONFIG_WINDOW_STACK_MODE
//           - ... and to _NET_WM_WINDOW_TYPE_DESKTOP (though someone created an unmerged patch:
//             https://github.com/ashinkarov/i3-extras/blob/master/i3-desktop-patch/README.md)
//
//           One possibility could be _NET_WM_WINDOW_TYPE_DOCK, which is used by i3bar/polybar etc
//           to implement status bars. Such window types are treated specially by i3wm: they are
//           docked to the top or bottom of the screen and are always resized to the full width.
//           However, while floating windows are displayed on top, tiled windows are not. For them,
//           i3wm ensures that they will never occupy the same space as a status bar.
//
//           I think the simplest solution that does not require patching i3wm is to simply draw
//           directly to the desktop window. This means a desktop widget cannot be represented as a
//           X window but instead needs to be fully managed by us, including rendering and event
//           handling.

template<class... Ts>
struct match : Ts...
{
	using Ts::operator()...;
};

template <typename T, typename... Fs>
constexpr decltype(auto) operator | (T const &v, match<Fs...> const &match)
{
	using std::visit;
    return visit(match, v);
}

template <typename T, typename... Fs>
constexpr decltype(auto) operator | (T &v, match<Fs...> const &match)
{
	using std::visit;
    return visit(match, v);
}


void request_events(xcb::Connection &conn, xcb_window_t window)
{
	// We don't use the keyboard/mouse events from the base X Window Protocol but instead use the X
	// Input 2 extension. Why?
	// 1. The X Window Protocol only allows a single client to receive button press events for a
	//    specific window. This is a problem for our use case because we need button events for the
	//    root window but i3 has already requested those events. Thus, requesting
	//    XCB_EVENT_MASK_KEY_PRESS would fail.
	// 2. It also supports many more features like touch gestures and raw input (though I don't use
	//    these features at the moment)
	//
	// With input events being delegated to the X Input 2 extension, we only remaining event we are
	// interested in are exposure events which notify us when we need to render our stuff.
	conn.request_window_events(window, XCB_EVENT_MASK_EXPOSURE);

	// <xcb/xinput.h> contains functions for both X Input 1.5 (XI) and X Input 2 (XI2). However,
	// which functions belong to which version was not apparent to me from the functions names or
	// from any comments. (Though functions starting with `xcb_input_xi_*` seem to belong to XI2.)
	//
	// In general, don't use the following functions as they belong to X Input 1.5:
	// - xcb_input_list_input_devices()
	// - xcb_input_open_device()
	// - xcb_input_select_extension_event()
	//
	// Instead, use the following X Input 2 functions:
	// - xcb_input_xi_query_device()
	// - xcb_input_xi_select_events()
	//
	// XI2 spec: https://xorg.freedesktop.org/archive/X11R7.7/doc/inputproto/XI2proto.txt
	struct XcbInputEventMask
	{
		xcb_input_device_id_t     deviceid;
		uint16_t                  mask_len;
		xcb_input_xi_event_mask_t mask;
	};
	XcbInputEventMask input_event_mask{
		.deviceid = XCB_INPUT_DEVICE_ALL_MASTER,
		.mask_len = 1,
		.mask = (xcb_input_xi_event_mask_t)(
			XCB_INPUT_XI_EVENT_MASK_BUTTON_PRESS   |
			XCB_INPUT_XI_EVENT_MASK_BUTTON_RELEASE |
			XCB_INPUT_XI_EVENT_MASK_MOTION
		),
	};
	// xcb_input_xi_select_events_checked() expects a xcb_input_event_mask_t, but for some reason,
	// that struct is missing the actual event mask. Thus, I pass the custom struct
	// XcbInputEventMask.
	// Also see https://stackoverflow.com/questions/76575480/listening-mouse-events-with-xlib-or-xcb
	xcb_void_cookie_t select_events_cookie = xcb_input_xi_select_events_checked (
		conn.inner,
		window,
		1, // num masks
		reinterpret_cast<xcb_input_event_mask_t const*>(&input_event_mask)
	);
	conn.throw_on_error(select_events_cookie, "selecting input events failed");
}

struct Atoms
{
	// These atoms are commonly used to store the background pixmap of the root window
	xcb_atom_t _XROOTPMAP_ID;
	xcb_atom_t ESETROOT_PMAP_ID;
};

Atoms init_atoms(xcb::Connection &conn)
{
	return Atoms{
		._XROOTPMAP_ID = conn.retrieve_atom("_XROOTPMAP_ID"),
		.ESETROOT_PMAP_ID = conn.retrieve_atom("ESETROOT_PMAP_ID"),
	};
}

xcb_pixmap_t get_background_pixmap(xcb::Connection &conn, xcb_screen_t const *screen, Atoms const &atoms)
{
	// See definition of picom's x_get_root_back_pixmap():
	// https://github.com/yshui/picom/blob/6d676824c457a933c52e3e92c5a1856466f90545/src/x.c#L943

	// TODO If retrieving the background pixmap using _XROOTPMAP_ID fails, try with ESETROOT_PMAP_ID
	xcb_get_property_cookie_t prop_cookie = xcb_get_property(
		conn.inner,
		false, // delete
		screen->root,
		atoms._XROOTPMAP_ID,
		XCB_ATOM_PIXMAP,
		0, // offset
		1 // length
	);

	xcb_get_property_reply_t *prop_reply = xcb_get_property_reply(conn.inner, prop_cookie, nullptr);
	if (not prop_reply)
		throw std::runtime_error("retrieving background pixmap failed");

	assert(xcb_get_property_value_length(prop_reply) == 4);
	xcb_pixmap_t pixmap = *static_cast<xcb_pixmap_t const*>(xcb_get_property_value(prop_reply));
	free(prop_reply);

	return pixmap;
}

struct X11Window
{
	xcb_window_t id;
	xcb_screen_t const *screen;
	xcb_visualid_t visual;
	int width;
	int height;
};

X11Window get_root_window(xcb_screen_t const *screen)
{
	return X11Window{
		.id = screen->root,
		.screen = screen,
		.visual = screen->root_visual,
		.width = screen->width_in_pixels,
		.height = screen->height_in_pixels,
	};
}

// Our goal is to draw directly to the desktop, i.e., the root window given by screen->root. When
// using i3 without any compositor, we can actually just do that. However, when using a compositor
// like picom, things get more complicated.
//
// The problem (for us at least) is that when using a compositor, the root window is never actually
// shown: The compositor creates a new window (the overlay window) that is put on top of all the
// other windows. Then, the compositor renders application windows onto this overlay window,
// potentially applying various effects. However, it seems that the compositor (or at least picom)
// does not consider the *contents* of the root window when rendering into the overlay window.
// Instead, it only queries the background pixmap of the root window and uses it as the background
// for the overlay window. Thus, whatever we draw into the root window is ignored by the compositor.
//
// To solve this, we create a override-redirect window that is stacked below all other windows and
// which we use to render our stuff. This approach is mentioned as "Option 1" here:
// https://github.com/yshui/picom/discussions/1487.

X11Window create_background_window(xcb::Connection &conn, xcb_screen_t const *screen, Atoms const &atoms)
{
	xcb::ValueList value_list;
	// I tried setting XCB_CW_BACK_PIXMAP to XCB_BACK_PIXMAP_PARENT_RELATIVE, which sets the
	// background pixmap to the one of the parent window. After all, this is exactly what we want,
	// especially because the spec says that changes to the background of the parent propagate to
	// the child. And when not using a compositor, this works as expected (though when not using a
	// compositor we don't need to create a new window in the first place because we can draw
	// directly to the root window, making this point moot).
	//
	// However, when using a compositor, there are two problems:
	// 1. xcb_clear_window() does not seem to actually clear anything
	// 2. Changes to the background of the parent are not propagated to the child
	//
	// For these reasons, we explicitly set the background to the one of the parent. In order to
	// solve the second problem, we listen to XCB_PROPERTY_NOTIFY on the parent to get notified
	// whenever the background changes.
	value_list.add(XCB_CW_BACK_PIXMAP, get_background_pixmap(conn, screen, atoms));
	value_list.add(XCB_CW_OVERRIDE_REDIRECT, true);

	xcb_window_t win_id = xcb_generate_id(conn.inner);
	xcb_void_cookie_t c = xcb_create_window_checked(
		conn.inner,
		XCB_COPY_FROM_PARENT, // depth
		win_id,
		screen->root,
		0, 0, // x, y
		screen->width_in_pixels,
		screen->height_in_pixels,
		0, // border width
		XCB_WINDOW_CLASS_INPUT_OUTPUT,
		screen->root_visual,
		value_list.mask,
		value_list.values
	);
	conn.throw_on_error(c, "creating window failed");

	xcb::set_window_stack_mode(conn, win_id, xcb::StackMode::BELOW);
	xcb_map_window(conn.inner, win_id);

	return X11Window{
		.id = win_id,
		.screen = screen,
		.visual = screen->root_visual,
		.width = screen->width_in_pixels,
		.height = screen->height_in_pixels,
	};
}

bool is_compositor_running(xcb::Connection &conn)
{
	// From the EWMH spec at https://specifications.freedesktop.org/wm/latest/ar01s08.html:
	//
	//     8.1 _NET_WM_CM_Sn Manager Selection
	//
	//     For each screen they manage, compositing manager MUST acquire ownership of a selection
	//     named _NET_WM_CM_Sn, where n is the screen number. Compositing managers MUST comply with
	//     the conventions for "Manager Selections" described in section 2.8 of the [ICCCM].
	//
	// To determine whether a compositor is running, we check whether the _NET_WM_CM_Sn atom exists
	// and whether it is currently owned by someone.

	std::string atom_NET_WM_CM_S_name = "_NET_WM_CM_S" + std::to_string(conn.preferred_screen_idx);
	xcb_atom_t atom_NET_WM_CM_S = conn.retrieve_atom(atom_NET_WM_CM_S_name, true);
	if (atom_NET_WM_CM_S == XCB_ATOM_NONE)
		return false;

	xcb_get_selection_owner_reply_t *owner_reply = xcb_get_selection_owner_reply(
		conn.inner,
		xcb_get_selection_owner(conn.inner, atom_NET_WM_CM_S),
		nullptr
	);
	if (not owner_reply)
		throw std::runtime_error("retrieving owner of _NET_WM_CM_S failed");

	bool is_owned = owner_reply->owner != XCB_NONE;
	free(owner_reply);

	return is_owned;
}

struct Color
{
	float r, g, b, a;
};

struct Widget
{
	bool contains_point(int px, int py)
	{
		return (
			px >= x and px < x + width and
			py >= y and py < y + height
		);
	}

	int x, y;
	int width, height;
	Color background_color;
};

struct DragState
{
	Widget *widget;
	int offset_x;
	int offset_y;
};

struct Deskart
{
	Deskart(xcb::Connection &conn, X11Window const &window)
	{
		this->window = window;
		this->surface = cairo_xcb_surface_create(
			conn.inner,
			window.id,
			xcb::get_visual(window.screen, window.visual),
			window.width,
			window.height
		);
		this->cr = cairo_create(surface);
	}

	void add_widget(Widget const &w)
	{
		widgets.push_back(std::make_unique<Widget>(w));
	}

	std::vector<std::unique_ptr<Widget>> widgets;
	std::optional<DragState> drag = std::nullopt;

	X11Window window;
	cairo_surface_t *surface;
	cairo_t *cr;
};

struct DrawTextOptions
{
	int width = -1;
	PangoAlignment alignment = PANGO_ALIGN_LEFT;
};

void draw_text(cairo_t *cr, std::string_view text, DrawTextOptions opts = {})
{
	PangoLayout *layout = pango_cairo_create_layout(cr);
	pango_layout_set_text(layout, text.data(), text.length());
	pango_layout_set_alignment(layout, opts.alignment);
	if (opts.width != -1)
		pango_layout_set_width(layout, opts.width * PANGO_SCALE);

	PangoFontDescription *font_desc = pango_font_description_from_string("Noto Serif Display Bold 27");
	pango_layout_set_font_description(layout, font_desc);
	pango_font_description_free(font_desc);

	pango_cairo_show_layout(cr, layout);
	g_object_unref(layout);
}

void render(xcb::Connection &conn, Deskart const &deskart)
{
	xcb::clear_window(conn, deskart.window.id);

	for (std::unique_ptr<Widget> const &w: deskart.widgets)
	{
		cairo_set_source_rgba(deskart.cr,
			w->background_color.r,
			w->background_color.g,
			w->background_color.b,
			w->background_color.a
		);
		cairo_rectangle(deskart.cr, w->x, w->y, w->width, w->height);
		cairo_fill(deskart.cr);

		cairo_move_to(deskart.cr, w->x, w->y);
		cairo_set_source_rgba(deskart.cr, 1., 1., 1., w->background_color.a);
		draw_text(deskart.cr, "Quests", {
			.width = w->width,
			.alignment = PANGO_ALIGN_CENTER,
		});
	}

	xcb_flush(conn.inner);
}

int main()
{
	xcb::Connection conn;
	xcb_screen_t *screen = conn.preferred_screen();
	Atoms atoms = init_atoms(conn);

	bool compositor_detected = is_compositor_running(conn);
	std::println("compositor detected: {}", compositor_detected);

	X11Window window = compositor_detected ?
		create_background_window(conn, screen, atoms) :
		get_root_window(screen);

	Deskart deskart(conn, window);
	deskart.add_widget({
		.x = 100,
		.y = 100,
		.width = 500,
		.height = 500,
		.background_color = Color(.0, .0, .0, .5),
	});

	request_events(conn, deskart.window.id);
	// We request property changes on the root window so we are notified when the background pixmap
	// changes
	conn.request_window_events(screen->root, XCB_EVENT_MASK_PROPERTY_CHANGE);
	xcb::EventListener listener(conn);

	render(conn, deskart);
	for (xcb::Event event: listener.events())
	{
		bool exit_loop = false;
		event | match
		{
			[&](xcb::Signal e)
			{
				if (e.signum == SIGINT || e.signum == SIGTERM)
					exit_loop = true;
			},
			[&](xcb_generic_event_t const *e)
			{
				switch (e->response_type & 0x7f)
				{
					case XCB_GE_GENERIC:
					{
						xcb_ge_generic_event_t const *ge = (xcb_ge_generic_event_t const*)e;
						switch (ge->event_type)
						{
							case XCB_INPUT_MOTION:
							case XCB_INPUT_BUTTON_PRESS:
							case XCB_INPUT_BUTTON_RELEASE:
							{
								xcb_input_button_press_event_t const *input_event = (xcb_input_button_press_event_t const*)ge;
								int mouse_x = input_event->event_x >> 16;
								int mouse_y = input_event->event_y >> 16;

								if (ge->event_type == XCB_INPUT_BUTTON_PRESS)
								{
									for (std::unique_ptr<Widget> &w: deskart.widgets)
									{
										if (w->contains_point(mouse_x, mouse_y))
										{
											deskart.drag = DragState{
												.widget = w.get(),
												.offset_x = w->x - mouse_x,
												.offset_y = w->y - mouse_y,
											};
										}
									}
								}
								else if (ge->event_type == XCB_INPUT_BUTTON_RELEASE)
								{
									deskart.drag = std::nullopt;
								}
								else if (ge->event_type == XCB_INPUT_MOTION)
								{
									if (deskart.drag)
									{
										Widget *w = deskart.drag->widget;
										w->x = mouse_x + deskart.drag->offset_x;
										w->y = mouse_y + deskart.drag->offset_y;
									}
								}

								render(conn, deskart);
							} break;
						}
					} break;

					case XCB_PROPERTY_NOTIFY:
					{
						xcb_property_notify_event_t const *prop_event = (xcb_property_notify_event_t const*)e;
						if (compositor_detected)
						{
							if (
								prop_event->window == screen->root and
								(prop_event->atom == atoms._XROOTPMAP_ID or prop_event->atom == atoms.ESETROOT_PMAP_ID)
							)
							{
								// The background pixmap has changed
								xcb_pixmap_t pixmap = get_background_pixmap(conn, screen, atoms);
								xcb_void_cookie_t change_cookie = xcb_change_window_attributes_checked(
									conn.inner,
									deskart.window.id,
									XCB_CW_BACK_PIXMAP,
									&pixmap
								);
								conn.throw_on_error(change_cookie, "xcb_change_window_attributes_checked failed");
								render(conn, deskart);
							}
						}
					} break;

					case XCB_EXPOSE:
					{
						render(conn, deskart);
					} break;
				}
			},
		};

		if (exit_loop)
			break;
	}

	xcb::clear_window_wait(conn, deskart.window.id);
}
