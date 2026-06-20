#pragma once

#include <generator>
#include <string>
#include <variant>

#include <poll.h>
#include <xcb/xcb.h>

namespace xcb {

struct Connection
{
	explicit Connection(char const *display_name = nullptr);
	~Connection();

	xcb_screen_t* preferred_screen();
	xcb_atom_t retrieve_atom(std::string_view atom_name);
	void request_window_events(xcb_window_t window, uint32_t events);

	// The cookie must come from one of the xcb_{...}_checked() functions
	void throw_on_error(xcb_void_cookie_t cookie, std::string const &msg);

	xcb_connection_t *inner;
	int preferred_screen_idx;
};

char const* connection_error_description(int error);
char const* protocol_error_description(int error);

struct Signal { int signum; };
using Event = std::variant<xcb_generic_event_t*, Signal>;
std::generator<Event> events(Connection &conn);

xcb_visualtype_t* get_visual(xcb_screen_t const *screen, xcb_visualid_t visual_id);
void clear_window(xcb::Connection &conn, xcb_window_t window);
void clear_window_wait(xcb::Connection &conn, xcb_window_t window);

} // namespace: xcb
