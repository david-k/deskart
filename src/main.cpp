#include "xcb.hpp"

#include <cassert>
#include <memory>
#include <optional>
#include <signal.h>
#include <print>
#include <vector>

#include <xcb/xinput.h>
#include <cairo/cairo.h>
#include <cairo/cairo-xcb.h>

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


struct RenderTarget
{
	xcb_window_t window;
	cairo_surface_t *surface;
	cairo_t *cr;
	int width;
	int height;
};

RenderTarget create_render_target(xcb::Connection &conn, xcb_screen_t const *screen)
{
	xcb_window_t window = screen->root;
	xcb_visualtype_t *desktop_visual = xcb::get_visual(screen, screen->root_visual);

	cairo_surface_t *surface = cairo_xcb_surface_create(
		conn.inner,
		window,
		desktop_visual,
		screen->width_in_pixels,
		screen->height_in_pixels
	);
	cairo_t *cr = cairo_create(surface);

	return RenderTarget{
		.window = window,
		.surface = surface,
		.cr = cr,
		.width = screen->width_in_pixels,
		.height = screen->height_in_pixels,
	};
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
	void add_widget(Widget const &w)
	{
		widgets.push_back(std::make_unique<Widget>(w));
	}

	std::vector<std::unique_ptr<Widget>> widgets;
	std::optional<DragState> drag = std::nullopt;
};

void render(xcb::Connection &conn, RenderTarget &target, Deskart const &deskart)
{
	xcb::clear_window(conn, target.window);

	for (std::unique_ptr<Widget> const &w: deskart.widgets)
	{
		cairo_set_source_rgba(target.cr,
			w->background_color.r,
			w->background_color.g,
			w->background_color.b,
			w->background_color.a
		);
		cairo_rectangle(target.cr, w->x, w->y, w->width, w->height);
		cairo_fill(target.cr);
	}

	xcb_flush(conn.inner);
}

int main()
{
	xcb::Connection conn;
	xcb_screen_t *screen = conn.preferred_screen();
	RenderTarget target = create_render_target(conn, screen);

	// We don't use the keyboard/mouse events from the base X Window Protocol but instead use the X
	// Input 2 extension. Why?
	// 1. It supports many more features like touch gestures and raw input.
	// 2. The X Window Protocol only allows a single client to receive button press events for a
	//    specific window. This is a problem for our use case because we need button events for the
	//    root window but i3 has already requested those events. Thus, requesting
	//    XCB_EVENT_MASK_KEY_PRESS would fail.
	//
	// With input events being delegated to the X Input 2 extension, we only remaining event we are
	// interested in are exposure events which notify us when we need to render our stuff.
	conn.request_window_events(target.window, XCB_EVENT_MASK_EXPOSURE);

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
	xcb_void_cookie_t select_events_cookie = xcb_input_xi_select_events_checked (
		conn.inner,
		target.window,
		1, // num masks
		reinterpret_cast<xcb_input_event_mask_t const*>(&input_event_mask)
	);
	conn.throw_on_error(select_events_cookie, "selecting input events failed");


	Deskart deskart;
	deskart.add_widget({
		.x = 100,
		.y = 100,
		.width = 500,
		.height = 500,
		.background_color = Color(.0, .0, .0, .5),
	});
	render(conn, target, deskart);

	for (xcb::Event event: xcb::events(conn))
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

								render(conn, target, deskart);
							} break;
						}
					} break;

					case XCB_EXPOSE:
					{
						render(conn, target, deskart);
					} break;
				}
			},
		};

		if (exit_loop)
			break;
	}

	xcb::clear_window_wait(conn, target.window);
}
