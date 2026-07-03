#pragma once

#include <cassert>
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
	// If only_if_exists is true and the atom does not exist, then XCB_ATOM_NONE is returned
	xcb_atom_t retrieve_atom(std::string_view atom_name, bool only_if_exists = false);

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

struct EventListener
{
	explicit EventListener(Connection &conn);
	~EventListener();

	std::generator<Event> events();

private:
	struct PollFds
	{
		constexpr static size_t count = 2;
		struct pollfd signals;
		struct pollfd xcb;
	};
	static void wait_for_events(PollFds &poll_fds);

	Connection &conn;
	PollFds poll_fds;
	sigset_t original_sset;
};

xcb_visualtype_t* get_visual(xcb_screen_t const *screen, xcb_visualid_t visual_id);
void clear_window(xcb::Connection &conn, xcb_window_t window);
void clear_window_wait(xcb::Connection &conn, xcb_window_t window);

// See X11 spec, "ConfigureWindow" request
enum class StackMode
{
	// "The window is placed at the top of the stack"
	ABOVE = XCB_STACK_MODE_ABOVE,
	// "The window is placed at the bottom of the stack"
	BELOW = XCB_STACK_MODE_BELOW,
	// "If any sibling occludes the window, then the window is placed at the top of the stack."
	TOP_IF = XCB_STACK_MODE_TOP_IF,
	// "If the window occludes any sibling, then the window is placed at the bottom of the stack."
	BOTTOM_IF = XCB_STACK_MODE_BOTTOM_IF,
	// "If any sibling occludes the window, then the window is placed at the top of the stack.
	// Otherwise, if the window occludes any sibling, then the window is placed at the bottom of the
	// stack."
	OPPOSITE = XCB_STACK_MODE_OPPOSITE,
};

void set_window_stack_mode(Connection &conn, xcb_window_t window, StackMode mode);



// This utility represents a BITMASKT and LISTofVALUE pair. From the X Window System spec:
//
//    The types BITMASK and LISTofVALUE are somewhat special. Various requests contain arguments of
//    the form:
//
//    value-mask: BITMASK
//    value-list: LISTofVALUE
//
//    These are used to allow the client to specify a subset of a heterogeneous collection of
//    optional arguments. The value-mask specifies which arguments are to be provided; each such
//    argument is assigned a unique bit position. The representation of the BITMASK will typically
//    contain more bits than there are defined arguments. The unused bits in the value-mask must be
//    zero (or the server generates a Value error). The value-list contains one value for each bit
//    set to 1 in the mask, from least significant to most significant bit in the mask. Each value
//    is represented with four bytes, but the actual value occupies only the least significant bytes
//    as required. The values of the unused bytes do not matter. 
//
// See https://xorg.freedesktop.org/archive/X11R7.7/doc/xproto/x11protocol.html#Common_Types
template<size_t N = 10>
struct ValueList
{
	void add(uint32_t value_bit, uint32_t value)
	{
		assert(pos < N);
		// The order of the values must match the numeric order of the value bits.
		assert(value_bit > mask);

		values[pos++] = value;
		mask |= value_bit;
	}

	uint32_t values[N];
	uint32_t mask = 0;
	size_t pos = 0;
};

} // namespace: xcb
