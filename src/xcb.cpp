#include "xcb.hpp"

#include <cassert>
#include <format>
#include <signal.h>
#include <span>
#include <sys/signalfd.h>

using namespace std::string_literals;

namespace xcb {

//------------------------------------------------------------------------------
// Connection
//------------------------------------------------------------------------------
Connection::Connection(char const *display_name) :
	inner{xcb_connect(display_name, &preferred_screen_idx)}
{
	if (int error = xcb_connection_has_error(inner))
		throw std::runtime_error("connecting to X server failed: "s + connection_error_description(error));
}

Connection::~Connection()
{
	xcb_disconnect(inner);
}

xcb_screen_t* Connection::preferred_screen()
{
	xcb_setup_t const *setup = xcb_get_setup(inner);
	xcb_screen_iterator_t screen_iter = xcb_setup_roots_iterator(setup);

	// screen_iter.rem refers to the number of remaining screens
	if (screen_iter.rem < preferred_screen_idx)
		throw std::runtime_error("server provided invalid preferred screen");

	for (int screen_idx = 0; screen_idx < preferred_screen_idx; ++screen_idx)
		xcb_screen_next(&screen_iter);

	return screen_iter.data;
}

xcb_atom_t Connection::retrieve_atom(std::string_view atom_name, bool only_if_exists)
{
	xcb_intern_atom_cookie_t cookie = xcb_intern_atom(
		inner,
		only_if_exists,
		atom_name.length(),
		atom_name.data()
	);
	xcb_intern_atom_reply_t *reply = xcb_intern_atom_reply(inner, cookie, nullptr);
	if (not reply)
		throw std::runtime_error("retrieving atom \"" + std::string(atom_name) + "\" failed");

	xcb_atom_t atom = reply->atom;
	free(reply);

	return atom;
}

void Connection::request_window_events(xcb_window_t window, uint32_t events)
{
	xcb_void_cookie_t c = xcb_change_window_attributes_checked(inner, window, XCB_CW_EVENT_MASK, &events);
	throw_on_error(c, "changing window attributes failed");
}

void Connection::throw_on_error(xcb_void_cookie_t cookie, std::string const &msg)
{
	xcb_generic_error_t *err = xcb_request_check(inner, cookie);
	if (err)
	{
		char const *error_desc = protocol_error_description(err->error_code);
		throw std::runtime_error(std::format("{}: {} ({})", msg, error_desc, err->error_code));
	}
}

char const* connection_error_description(int error)
{
	switch (error)
	{
		case XCB_CONN_ERROR: return "socket error, pipe error or other stream error";
		case XCB_CONN_CLOSED_EXT_NOTSUPPORTED: return "extension not supported";
		case XCB_CONN_CLOSED_MEM_INSUFFICIENT: return "insufficient memory";
		case XCB_CONN_CLOSED_REQ_LEN_EXCEED: return "request rejected by server due to being too large";
		case XCB_CONN_CLOSED_PARSE_ERR: return "parsing display string failed";
		case XCB_CONN_CLOSED_INVALID_SCREEN: return "server does not have a screen matching the display";
		default: return "unknown error";
	}
}

char const* protocol_error_description(int error)
{
	switch (error)
	{
		case 1:  return "bad request";
		case 2:  return "bad value";
		case 3:  return "bad window";
		case 4:  return "bad pixmap";
		case 5:  return "bad atom";
		case 6:  return "bad cursor";
		case 7:  return "bad font";
		case 8:  return "bad match";
		case 9:  return "bad drawable";
		case 10: return "bad access";
		case 11: return "bad alloc";
		case 12: return "bad colormap";
		case 13: return "bad gcontext";
		case 14: return "bad idchoice";
		case 15: return "bad name";
		case 16: return "bad length";
		case 17: return "bad implementation";
		default: return "unknown error";
	}
}

//------------------------------------------------------------------------------
// Events
//------------------------------------------------------------------------------
constexpr static int signals_to_handle[] = {SIGINT, SIGTERM};

static sigset_t make_sigset(std::span<int const> signals)
{
	sigset_t sset;
	sigemptyset(&sset);
	for (int signum: signals)
		sigaddset(&sset, signum);

	return sset;
}

EventListener::EventListener(Connection &conn) :
	conn(conn)
{
	// Block signals so we can read them via signalfd
	sigset_t sset = make_sigset(signals_to_handle);
	if (pthread_sigmask(SIG_SETMASK, &sset, &original_sset) != 0)
		throw std::runtime_error("pthread_sigmask failed");

	int signal_fd = signalfd(-1, &sset, SFD_NONBLOCK | SFD_CLOEXEC);
	if (signal_fd == -1)
		throw std::runtime_error("signalfd failed");

	int conn_fd = xcb_get_file_descriptor(conn.inner);
	poll_fds = {
		.signals = {.fd = signal_fd, .events = POLLIN, .revents = 0},
		.xcb = {.fd = conn_fd, .events = POLLIN, .revents = 0},
	};
}

EventListener::~EventListener()
{
	pthread_sigmask(SIG_SETMASK, &original_sset, nullptr);
	close(poll_fds.signals.fd);
}

std::generator<Event> EventListener::events()
{
	EventListener state(conn);
	for (;;)
	{
		wait_for_events(state.poll_fds);
		if (state.poll_fds.signals.revents & POLLIN)
		{
			for (;;)
			{
				struct signalfd_siginfo fdsi;
				ssize_t bytes_read = read(state.poll_fds.signals.fd, &fdsi, sizeof(fdsi));
				if (bytes_read == -1)
				{
					if (errno == EAGAIN)
						break;
					else
						throw std::runtime_error("reading from signalfd failed");
				}
				assert(bytes_read == sizeof(fdsi));
				co_yield Signal(fdsi.ssi_signo);
			}
		}
		if (state.poll_fds.xcb.revents & POLLIN)
		{
			while (xcb_generic_event_t *event = xcb_poll_for_event(conn.inner))
			{
				co_yield event;
				free(event);
			}
		}
	}
}

void EventListener::wait_for_events(PollFds &poll_fds)
{
	for (;;)
	{
		// Wait for either signalfd or xcb to become ready
		int result = poll((struct pollfd*)&poll_fds, PollFds::count, -1);
		if (result == -1)
		{
			if (errno == EINTR)
				continue;

			throw std::runtime_error("poll failed");
		}
		else
			break;
	}
}

//------------------------------------------------------------------------------
// Misc
//------------------------------------------------------------------------------
xcb_visualtype_t* get_visual(xcb_screen_t const *screen, xcb_visualid_t visual_id)
{
	xcb_depth_iterator_t depth_it = xcb_screen_allowed_depths_iterator(screen);
	xcb_visualtype_t *visual = nullptr;
	while (depth_it.rem)
	{
		xcb_visualtype_t *visuals = xcb_depth_visuals(depth_it.data);
		for (uint16_t i = 0; i < depth_it.data->visuals_len; ++i)
		{
			if (visuals[i].visual_id == visual_id)
			{
				visual = &visuals[i];
				goto done;
			}
		}
		xcb_depth_next(&depth_it);
	}

done:
	if (not visual)
		throw std::runtime_error("visual not found");

	return visual;
}

void clear_window(xcb::Connection &conn, xcb_window_t window)
{
	xcb_clear_area(
		conn.inner, 0, window,
		0, 0, // x, y
		0, 0  // zero width/height is replaced with full window width/height
	);
}

void clear_window_wait(xcb::Connection &conn, xcb_window_t window)
{
	xcb_void_cookie_t c = xcb_clear_area_checked(
		conn.inner, 0, window,
		0, 0, // x, y
		0, 0  // zero width/height is replaced with full window width/height
	);
	// Wait until we receive an answer from the server indicating that xcb_clear_area() has taken
	// effect. xcb_flush() is not enough as it only ensures that the request has been send but does
	// not wait until it has been processed.
	xcb_request_check(conn.inner, c);
}

void set_window_stack_mode(Connection &conn, xcb_window_t window, StackMode mode)
{
	xcb_void_cookie_t c = xcb_configure_window_checked(
		conn.inner,
		window,
		XCB_CONFIG_WINDOW_STACK_MODE,
		(uint32_t const*)&mode
	);
	conn.throw_on_error(c, "changing window stack mode failed");
}

} // namespace: xcb
