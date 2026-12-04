/*
 * Copyright (C) 2001-2026 Jan Vidar Krey, janvidar@extatic.org
 * See the file "COPYING" for licensing details.
 */

#include <samurai/samurai.h>
#include <samurai/io/net/socketglue.h>
#include <samurai/io/net/bandwidth.h>
#include <samurai/io/net/socketbase.h>
#include <samurai/io/net/socket.h>
#include <memory>
#include <samurai/error.h>
#include <samurai/io/net/dns/resolver.h>
#include <samurai/io/net/socketaddress.h>
#include <samurai/io/net/socketevent.h>
#include <samurai/io/net/socketmonitor.h>
#include <samurai/io/net/tlsfactory.h>
#include <samurai/io/net/tlsfactory-openssl.h>
#include <samurai/io/net/tlscontext.h>
#include <samurai/eventloop.h>

#include <stdio.h>
#ifdef SAMURAI_POSIX
#include <sys/time.h>
#endif
#include <time.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <limits.h>

#ifdef SAMURAI_POSIX
#include <sys/uio.h>
#endif

Samurai::IO::Net::Socket::Socket(Samurai::EventLoop& loop_, Samurai::IO::Net::SocketEventHandler* eh, const std::string& address_, uint16_t port_) :
	SocketBase(loop_),
	address(nullptr),
	port(port_),
	autoConnectAfterLookup(false),
	eventHandler(eh),
	timer(nullptr),
	connect_timeout(std::chrono::seconds(CONNECT_TIMEOUT)),
	outbound(true),
	readable(0),
	writable(false)
	/* Taken now rather than read at connect() time, so that moving the process
	   default never disturbs a connection already under way. */
	,proxy(Samurai::IO::Net::ProxySettings::getDefault())
	,tls(nullptr)
{
	address = std::make_unique<InetAddress>(address_);
}

Samurai::IO::Net::Socket::Socket(Samurai::EventLoop& loop_, SocketEventHandler* eh, const InetAddress& addr_, uint16_t port_) :
	SocketBase(loop_),
	address(nullptr),
	port(port_),
	autoConnectAfterLookup(false),
	eventHandler(eh),
	timer(nullptr),
	connect_timeout(std::chrono::seconds(CONNECT_TIMEOUT)),
	/* Outbound: a caller naming where to go is going there. This said false,
	   which nothing read until isProxied() did - a socket built this way is no
	   less ours than one built from a name, and a caller that resolved the
	   address itself still wants the connection tunnelled. */
	outbound(true),
	readable(0),
	writable(false)
	,proxy(Samurai::IO::Net::ProxySettings::getDefault())
	,tls(nullptr)
{
	address = std::make_unique<InetAddress>(addr_);
}

Samurai::IO::Net::Socket::Socket(Samurai::EventLoop& loop_, socket_t sd_, const Samurai::IO::Net::SocketAddress& addr_) :
	SocketBase(loop_, sd_, addr_, SocketType::Stream),
	address(nullptr),
	port(0),
	autoConnectAfterLookup(false),
	eventHandler(nullptr),
	timer(nullptr),
	connect_timeout(std::chrono::seconds(CONNECT_TIMEOUT)),
	outbound(false),
	readable(0),
	writable(false)
	/* No proxy, whatever the process default says: this wraps a descriptor
	   ServerSocket accepted, which is already connected to whoever called. */
	,proxy()
	,tls(nullptr)
{

}


Samurai::IO::Net::Socket::~Socket() {
	TLSDeinitialize();
	close();

}

void Samurai::IO::Net::Socket::setEventHandler(Samurai::IO::Net::SocketEventHandler* eh)
{
	if (!eventHandler && eh && sd != INVALID_SOCKET)
	{
		setMonitor(Samurai::IO::Net::SocketMonitor::Triggers::Read);
	}
	eventHandler = eh;
}

void Samurai::IO::Net::Socket::setConnectTimeout(std::chrono::milliseconds timeout)
{
	connect_timeout = timeout;
}

void Samurai::IO::Net::Socket::setProxy(const Samurai::IO::Net::ProxySettings& settings)
{
	if (state != SocketState::Disconnected) return;
	proxy = settings;
}


std::string Samurai::IO::Net::Socket::getPeerName() const
{
	if (!address) return std::string();

	/* The name if there is one, and the address written out if there is not: an
	   InetAddress built from raw bytes carries no name, and answering nothing
	   for it would leave a proxied socket with no peer to ask for. */
	if (!address->getHostname().empty()) return address->getHostname();
	return address->getAddress();
}


void Samurai::IO::Net::Socket::lookup() {
	if (state != SocketState::Disconnected) return;

	/*
	 * A proxied socket resolves nothing about its peer. This is the one call
	 * that would hand the name to the system resolver, which is a plaintext
	 * question to whatever resolv.conf names and tells that server exactly who
	 * is about to be contacted - no matter that the connection itself is
	 * tunnelled. Refusing is the whole feature; connect() needs no address.
	 */
	if (isProxied())
	{
		if (eventHandler)
			eventHandler->EventError(this, Samurai::IO::Net::SocketError::HostNotFound,
			                         "A proxied socket does not resolve its peer");
		return;
	}

	if (!getLoop())
	{
		if (eventHandler)
			eventHandler->EventError(this, Samurai::IO::Net::SocketError::HostNotFound,
			                         "The event loop this socket was made on is gone");
		return;
	}

	if (address) {
		const std::shared_ptr<SocketBase> keep = weak_from_this().lock();

		if (eventHandler) eventHandler->EventHostLookup(this);
		address->lookup(*getLoop(), this);
	}
}


void Samurai::IO::Net::Socket::handleMonitorEvent(Samurai::IO::Net::SocketMonitor::Triggers trig)
{
	if (any(trig & Samurai::IO::Net::SocketMonitor::Triggers::Read))
	{
		switch (state)
		{
			case SocketState::Connected:
			{
				char buf[1];
#ifndef SAMURAI_WINSOCK
				int x = recv(sd, &buf, 1, MSG_PEEK | MSG_DONTWAIT);
#else
				int x = recv(sd, (char*) &buf, 1, MSG_PEEK);
#endif
				if (x > 0)
				{
					internal_canRead();
				}
				else if (x == 0)
				{
					internal_closed();
				}
				else if (x == -1)
				{
					if (Samurai::IO::Net::net_error() != EAGAIN && Samurai::IO::Net::net_error() != EINTR)
					{
						QERR("Socket recv error: %d (%s) (x=%d)\n", Samurai::IO::Net::net_error(), Samurai::IO::Net::net_error_text(Samurai::IO::Net::net_error()), x);
						internal_error(Samurai::IO::Net::net_error());
					}
				}
			}
			break;


			case SocketState::ProxyHandshake:
			case SocketState::SSLBye:
			case SocketState::SSLHandshake:
			case SocketState::SSLConnected:
				/* NOTE: This is a *read* event, so it has to dispatch to
				   internal_canRead().

				   No MSG_PEEK probe as in the SocketState::Connected case above: a
				   complete TLS record may already be buffered inside the
				   TLS library while the socket itself reads empty, so
				   peeking would skip valid reads. End-of-stream arrives
				   as TlsStatus::Closed through read() instead. */
				internal_canRead();
				internal_stream_end();
				break;


			default:
				// ignore
				break;
		}
	}

	if (any(trig & Samurai::IO::Net::SocketMonitor::Triggers::Write))
	{
		switch (state)
		{
			case SocketState::Connecting:
				internal_connected();
				break;

			case SocketState::ProxyHandshake:
			case SocketState::SSLBye:
			case SocketState::SSLHandshake:
			case SocketState::Connected:
			case SocketState::SSLConnected:
				internal_canWrite();
				break;

			default:
				// ERROR!
				break;
		}
	}

	/* NOTE: Handled last, so that data still buffered on a socket that has
	   also errored is delivered before the connection is torn down. */
	if (any(trig & (Samurai::IO::Net::SocketMonitor::Triggers::Error | Samurai::IO::Net::SocketMonitor::Triggers::Close)))
	{
		/* The Samurai::IO::Net::SocketMonitor::Triggers::Read path may already have torn this down; do not report twice. */
		if (state == SocketState::Invalid || state == SocketState::Disconnected)
			return;

		/*
		 * A connection still being made that "closes" was refused or reset: kqueue
		 * says so as end-of-stream on the read side, before any write readiness.
		 * internal_connected() reads SO_ERROR (once - reading clears it) and fails
		 * the attempt the way a write-side refusal does, leaving it retryable.
		 */
		if (state == SocketState::ProxyHandshake)
		{
			internal_proxy_failed();
		}
		else if (state == SocketState::Connecting)
		{
			internal_connected();
		}
		else if (any(trig & Samurai::IO::Net::SocketMonitor::Triggers::Error))
		{
			int value = 0;
			socklen_t valsize = sizeof(value);
			if (Samurai::IO::Net::get_sockopt(sd, SOL_SOCKET, SO_ERROR, &value, &valsize) != 0)
				value = 0;
			internal_error(value);
		}
		else
		{
			internal_closed();
		}
	}
}


size_t Samurai::IO::Net::Socket::bufferedInput() const
{
	if (state != SocketState::SSLConnected || !tls) return 0;
	return tls->pending();
}

void Samurai::IO::Net::Socket::internal_canRead()
{
	if (state == SocketState::ProxyHandshake)
	{
		internal_proxy_pump();
		return;
	}

	if (state == SocketState::Connected
		|| state == SocketState::SSLConnected
	) {
		if (eventHandler)
			eventHandler->EventDataAvailable(this);
	}

	if (state == SocketState::SSLHandshake)
	{
		TLSsendHandshake();
	}

	if (state == SocketState::SSLBye)
	{
		TLSsendGoodbye();
	}
}

void Samurai::IO::Net::Socket::internal_canWrite()
{
	if (state == SocketState::ProxyHandshake)
	{
		internal_proxy_pump();
		return;
	}

	if (state == SocketState::Connected
		|| state == SocketState::SSLConnected
	)
	{
		if (eventHandler)
			eventHandler->EventCanWrite(this);
	}

	if (state == SocketState::SSLHandshake)
	{
		TLSsendHandshake();
	}

	if (state == SocketState::SSLBye)
	{
		TLSsendGoodbye();
	}
}

/**
 * What kind of failure an errno is, and what to call it.
 *
 * Both halves matter and the class is the half that was being thrown away: every
 * error out of internal_error() was reported as SocketUnknown with a message that
 * did name the cause, so a caller could show "No route to host" and had no way to
 * tell it from any other failure - which is no use to anything deciding whether
 * the failure is worth retrying.
 */
static Samurai::IO::Net::SocketError classify_socket_error(int socket_error,
                                                          const char*& message)
{
	using Samurai::IO::Net::SocketError;

	switch (socket_error)
	{
		case ETIMEDOUT:
			message = "Connection timed out";
			return SocketError::ConnectionTimeout;
		case ECONNREFUSED:
			message = "Connection refused";
			return SocketError::ConnectionRefused;
		case EHOSTUNREACH:
			message = "No route to host";
			return SocketError::HostUnreachable;
		case EHOSTDOWN:
			message = "Host is down";
			return SocketError::HostDown;
		case ENETDOWN:
			message = "Network is down";
			return SocketError::NetDown;
		case ENETUNREACH:
			message = "Network is unreachable";
			return SocketError::NetUnreachable;
		case ENETRESET:
			message = "Network dropped connection because of reset";
			return SocketError::SocketUnknown;
		case ECONNRESET:
			message = "Connection reset by peer";
			return SocketError::SocketUnknown;
		case ECONNABORTED:
			message = "Software caused connection abort";
			return SocketError::SocketUnknown;
		case EOPNOTSUPP:
			message = "Operation not supported";
			return SocketError::SocketUnknown;
		case EAFNOSUPPORT:
			message = "Address family not supported";
			return SocketError::SocketUnknown;
		case EADDRINUSE:
			message = "Address is in use";
			return SocketError::SocketUnknown;
		case EADDRNOTAVAIL:
			message = "Address is not available";
			return SocketError::SocketUnknown;
		case EPROTO:
			message = "Protocol error";
			return SocketError::SocketRead;
	}

	message = "Unknown socket error.";
	return SocketError::SocketUnknown;
}

/*
 * Both of these release the descriptor, and both do it before reporting.
 *
 * Releasing it is the half that was missing: a connection that failed or that
 * the peer closed is over, and nothing here was ever going to read or write it
 * again - but only ~Socket closed it, so a socket whose owner kept hold of it
 * afterwards, or was itself waiting to be deleted, left a descriptor open for
 * the life of the process. A client that fails to reach a hub and retries does
 * that once a minute.
 *
 * Doing it first is the same reasoning as internal_proxy_failed(): close()
 * unregisters, so the socket is out of the event loop before the handler is
 * entitled to drop the last reference to it. Nothing is lost by the order, since
 * a socket in either state refuses reads and writes in any case.
 */
void Samurai::IO::Net::Socket::internal_error(int socket_error) {
	state = SocketState::Invalid;

	const char* message = 0;
	const Samurai::IO::Net::SocketError classified =
		classify_socket_error(socket_error, message);

	close();
	if (eventHandler) eventHandler->EventError(this, classified, message);
}

void Samurai::IO::Net::Socket::internal_closed() {
	state = SocketState::Disconnected;
	close();
	if (eventHandler) eventHandler->EventDisconnected(this);
}

void Samurai::IO::Net::Socket::internal_stream_end() {
	const StreamEnd how = stream_end;
	stream_end = StreamEnd::None;

	if (how == StreamEnd::None) return;

	if (state == SocketState::Invalid || state == SocketState::Disconnected)
		return;

	if (how == StreamEnd::Failed)
		internal_error(EPROTO);
	else
		internal_closed();
}

void Samurai::IO::Net::Socket::internal_connected() {
	/* On every platform: Winsock reports a refused connect this way too, and
	   without asking it read as connected. */
	int value = 0;
	socklen_t valsize = sizeof(value);
	int ret = Samurai::IO::Net::get_sockopt(sd, SOL_SOCKET, SO_ERROR, &value, &valsize);
	if (ret != 0 || value != 0) {
		/* Classified the same way as any other failure; see classify_socket_error. */
		const char* classified = 0;
		Samurai::IO::Net::SocketError sockErr =
			classify_socket_error(value, classified);

		/* The classified text first: strerror() knows no Winsock codes. */
		const char* error = classified ? classified : (value != 0 ? Samurai::IO::Net::net_error_text(value) : nullptr);
		state = SocketState::Disconnected;
		close();
		if (eventHandler) eventHandler->EventError(this, sockErr, error);
		return;
	}

	/*
	 * The descriptor is connected - but to the proxy, so end to end there is
	 * nothing yet. EventConnected is withheld until the proxy confirms the peer,
	 * which is what lets everything above this stay unchanged: a handler that
	 * starts a TLS handshake when it is told it is connected starts it inside
	 * the tunnel, because it is not told until there is one.
	 *
	 * The connect timer is deliberately left armed. From a caller's point of
	 * view the connection is still being made, and a proxy that accepts the TCP
	 * connection and then says nothing has to time out like any other peer that
	 * never answers.
	 */
	if (isProxied() && handshake)
	{
		state = SocketState::ProxyHandshake;
		internal_proxy_pump();
		return;
	}

	toggleWriteNotifier(false);
	state = SocketState::Connected;
	if (eventHandler) eventHandler->EventConnected(this);
}


void Samurai::IO::Net::Socket::internal_proxy_failed()
{
	const char* message = "Proxy handshake failed";
	Samurai::IO::Net::SocketError code = Samurai::IO::Net::SocketError::ProxyProtocol;

	/* A handshake cut short by the connection has not failed by itself yet, and
	   would report its default; closed() fails it as the proxy hanging up. It is a
	   no-op on one that already failed, which keeps that failure's own reason. */
	if (handshake)
	{
		handshake->closed();
		code = handshake->getError(message);
	}

	handshake.reset();
	state = SocketState::Invalid;
	/* close() disables the monitor on the way out, so the socket is out of the
	   loop before the handler is entitled to release the last reference to it. */
	close();
	if (eventHandler) eventHandler->EventError(this, code, message);
}


void Samurai::IO::Net::Socket::internal_proxy_pump()
{
	if (!handshake) return;

	bool want_write = false;
	std::error_code ec;
	const Samurai::IO::Net::ProxyHandshake::Status status =
		Samurai::IO::Net::proxy_pump(*handshake, sd, want_write, ec);

	/* A proxy that hangs up with our request unread resets the connection on some
	   systems; that is the proxy failing the handshake, not the peer going away. */
	if (ec)
	{
		const int value = ec.value();
		if (value == ECONNRESET || value == EPIPE || value == ECONNABORTED) internal_proxy_failed();
		else internal_error(value);
		return;
	}

	toggleWriteNotifier(want_write);

	if (status == Samurai::IO::Net::ProxyHandshake::Status::Failed)
	{
		internal_proxy_failed();
		return;
	}

	if (status != Samurai::IO::Net::ProxyHandshake::Status::Done) return;

	/*
	 * Through. The tunnel is a stream like any other from here on, and the
	 * handshake object has nothing left to hold: by construction it read no
	 * further than the last byte of the reply, so none of the peer's own bytes
	 * were swallowed on the way.
	 *
	 * This is where the connect deadline is finally disarmed, and where the
	 * application is told - which is what makes a TLS handshake started from
	 * EventConnected run inside the tunnel rather than to the proxy.
	 */
	handshake.reset();
	timer.reset();
	toggleWriteNotifier(false);
	state = SocketState::Connected;
	if (eventHandler) eventHandler->EventConnected(this);
}


void Samurai::IO::Net::Socket::internal_timeout() {
	state = SocketState::Disconnected;
	close();
	if (eventHandler) eventHandler->EventError(this, Samurai::IO::Net::SocketError::ConnectionTimeout, "Connection timed out.");
}


void Samurai::IO::Net::Socket::connect()
{
	if (!(state == SocketState::Disconnected || state == SocketState::HostFound)) return;

	if (!getLoop())
	{
		if (eventHandler)
			eventHandler->EventError(this, Samurai::IO::Net::SocketError::SocketUnknown,
			                         "The event loop this socket was made on is gone");
		return;
	}

	/*
	 * This is the branch that stops the leak. Directly, a name has to become an
	 * address before there is anything to connect to; through a proxy it does
	 * not, because the name is what gets sent. So the lookup below is skipped
	 * entirely rather than being made conditional further down: there is no path
	 * from here to the resolver.
	 */
	if (isProxied())
	{
		internal_connect_proxy();
		return;
	}

	if (addr == nullptr) {
		autoConnectAfterLookup = true;
		lookup();
		return;
	}

	internal_connect_addr();
}


/**
 * Connect to the proxy, which is where a proxied socket goes.
 *
 * The proxy is normally written as a literal - 127.0.0.1 for Tor - and then
 * there is nothing to resolve. A proxy named rather than numbered is resolved
 * locally, which is not the leak this feature exists to close: the name being
 * looked up is the proxy's, and the proxy is about to be told everything in any
 * case. The peer's name is never looked up.
 */
void Samurai::IO::Net::Socket::internal_connect_proxy()
{
	/*
	 * Built before anything is connected, so that a request the proxy must not
	 * be asked - a peer on the local network, a name too long to encode - is
	 * refused without opening a connection to it, and without telling it the
	 * name. Whether it can be expressed does not depend on reaching the proxy.
	 *
	 * Built afresh each time rather than kept: one left over from a connection
	 * that failed part way through is half-negotiated, and resuming it against a
	 * proxy that has never heard of it would send the second half of an exchange
	 * as though it were the first.
	 */
	handshake = Samurai::IO::Net::ProxyHandshake::connect(proxy, getPeerName(), port);

	if (!handshake || handshake->getStatus() == Samurai::IO::Net::ProxyHandshake::Status::Failed)
	{
		internal_proxy_failed();
		return;
	}

	if (!proxy_address)
		proxy_address = std::make_unique<InetAddress>(proxy.getHost());

	if (!proxy_address->isResolved())
	{
		/* Not through lookup(), which now refuses to resolve anything for a
		   proxied socket and reports EventHostLookup - an event about the peer
		   that the application did not ask for and this is not. */
		lookup_target = LookupTarget::Proxy;
		proxy_address->lookup(*getLoop(), this);
		return;
	}

	addr = std::make_unique<InetSocketAddress>(*proxy_address, proxy.getPort());
	internal_connect_addr();
}


void Samurai::IO::Net::Socket::setReuseLocalPort(uint16_t port)
{
	reuse_local_port = true;
	local_port = port;
}


void Samurai::IO::Net::Socket::setLocalAddress(const Samurai::IO::Net::InetAddress& address)
{
	local_address = std::make_unique<Samurai::IO::Net::InetAddress>(address);
}


void Samurai::IO::Net::Socket::internal_connect_addr()
{
	if (!createDescriptor(addr->getSockAddrFamily())) {
		state = SocketState::Invalid;
		close();
		if (eventHandler) eventHandler->EventError(this, Samurai::IO::Net::SocketError::SocketUnknown, Samurai::IO::Net::net_error_text(Samurai::IO::Net::net_error()));
		return;
	}

	if (!setNonBlocking(true)) {
		state = SocketState::Invalid;
		close();
		if (eventHandler) eventHandler->EventError(this, Samurai::IO::Net::SocketError::SocketUnknown, Samurai::IO::Net::net_error_text(Samurai::IO::Net::net_error()));
		return;
	}

	/*
	 * Between the descriptor existing and the connection starting, which is the
	 * only moment a local address can be chosen. Both options are needed together:
	 * the port is one another socket already holds, so it cannot be bound without
	 * permission to share it - see setReuseLocalPort().
	 *
	 * A refusal is reported rather than ignored. Carrying on would connect from
	 * some other port, and a caller that asked for this one asked because the
	 * peer is being told which port to expect.
	 */
	if (reuse_local_port || local_address) {
		std::error_code ec;

		/* Only the port-sharing case needs these, and they are not free: a
		   socket that did not ask to share its port should not be sharing it. */
		if (reuse_local_port) {
#ifdef SAMURAI_WINSOCK
			/* Sharing with another outgoing socket, which is what Winsock's own
			   SO_REUSEADDR does - unlike setReuseAddress(), which there makes a
			   port exclusive for a listener. No SO_REUSEPORT on Windows. */
			int on = 1;
			const bool shared = Samurai::IO::Net::set_sockopt(sd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on)) != SOCKET_ERROR;
			if (!shared) ec = Samurai::system_error(Samurai::IO::Net::net_error());
#else
			const bool shared = setReuseAddress(true, ec) && setReusePort(true, ec);
#endif
			if (!shared) {
				state = SocketState::Invalid;
				close();
				if (eventHandler) eventHandler->EventError(this, Samurai::IO::Net::SocketError::SocketUnknown, "the local port could not be made shareable");
				return;
			}
		}

		/*
		 * A shareable socket binds even with no port asked for. A port connect()
		 * assigns may be handed to other connections too, from any process, and
		 * the first of those that did not ask to share it keeps every later bind
		 * to it out; one taken by bind() is never handed out that way.
		 */
		if (local_port || local_address || reuse_local_port) {
			/* The same family as the peer, since that is what the descriptor is. */
			const bool six = addr->getSockAddrFamily() == AF_INET6;

			if (local_address) {
				const bool src_six =
					local_address->getType() == Samurai::IO::Net::InetAddress::Version::IPv6;
				if (!local_address->isValid() || src_six != six) {
					state = SocketState::Invalid;
					close();
					if (eventHandler) eventHandler->EventError(this, Samurai::IO::Net::SocketError::SocketUnknown, "the source address is not of the peer's address family");
					return;
				}
			}

			Samurai::IO::Net::InetAddress any(six ? "::" : "0.0.0.0");
			Samurai::IO::Net::InetSocketAddress local(
				local_address ? *local_address : any, local_port);

			if (!bind(&local, ec)) {
				state = SocketState::Invalid;
				close();
				if (eventHandler) eventHandler->EventError(this, Samurai::IO::Net::SocketError::SocketUnknown, local_address ? "the source address asked for could not be bound" : "the local port asked for could not be bound");
				return;
			}
		}
	}

	setMonitor(Samurai::IO::Net::SocketMonitor::Triggers::Read |  Samurai::IO::Net::SocketMonitor::Triggers::Write);

	// connect and reset connection timer.
	timer.reset();

	int ret = ::connect(sd, addr->getSockAddr(), addr->getSockAddrSize());
	timer = std::make_unique<Samurai::Timer>(*getLoop(), this, connect_timeout, true);
	if (ret == -1) {
		/* Winsock says a non-blocking connect is under way with WSAEWOULDBLOCK. */
		const int pending = Samurai::IO::Net::net_error();
		if (pending == EINPROGRESS || pending == EWOULDBLOCK) {
			state = SocketState::Connecting;
			if (eventHandler) {
				eventHandler->EventConnecting(this);
			}
			return;
		} else {
			state = SocketState::Invalid;
			close();
			if (eventHandler) eventHandler->EventError(this, Samurai::IO::Net::SocketError::SocketUnknown, Samurai::IO::Net::net_error_text(Samurai::IO::Net::net_error()));
			return;
		}
	}

	internal_connected();
}


/*
 * Closed before the handler is told, for the reason internal_closed() is: the
 * handler is entitled to release the last reference to this socket, and the
 * close() that used to follow the report then ran on freed memory. Every caller
 * that reaches here from outside a monitor callback - the local hub's deferred
 * disconnect among them - had to hold a reference of its own to work around that.
 */
void Samurai::IO::Net::Socket::disconnect() {
	bool was_up = false;

	switch (state) {
		case SocketState::Connecting:
		case SocketState::ProxyHandshake:
		case SocketState::Connected:
		case SocketState::SSLHandshake:
		case SocketState::SSLConnected:
		case SocketState::SSLBye:
			state = SocketState::Disconnected;
			was_up = true;
			break;

		default:
			break;
	}

	close();

	if (was_up && eventHandler) eventHandler->EventDisconnected(this);
}


ssize_t Samurai::IO::Net::Socket::write(const char* data, size_t length) {
	if (state != SocketState::Connected
	 && state != SocketState::SSLConnected
		)
	{
		if (eventHandler) eventHandler->EventError(this, Samurai::IO::Net::SocketError::SocketWrite, "Not connected");
		return 0;
	}

	ssize_t ret = 0;

	if (state == SocketState::SSLConnected && tls)
	{
		Samurai::IO::Net::TlsFactory::TlsStatus status;

		ret = tls->write(data, length, status);

		switch (status) {
			case Samurai::IO::Net::TlsFactory::TlsStatus::Ok:
				if (ret > 0) noteProgress();
				return ret;

			case Samurai::IO::Net::TlsFactory::TlsStatus::WantWrite:
				toggleWriteNotifier(true);
				return 0;

			case Samurai::IO::Net::TlsFactory::TlsStatus::WantRead:
				return 0;

			case Samurai::IO::Net::TlsFactory::TlsStatus::Closed:
			case Samurai::IO::Net::TlsFactory::TlsStatus::Error:
				if (eventHandler) eventHandler->EventTLSDisconnected(this);
				state = SocketState::Invalid;
				close();
				if (eventHandler) eventHandler->EventError(this, Samurai::IO::Net::SocketError::SocketWrite, "FIXME: SSL/TLS send error");
				return -1;

			default:
				break;
		}
	}
	else
	{
		ret = ::send(sd, data, length, Samurai::IO::Net::send_flags);
		if (ret == -1) {
			if (Samurai::IO::Net::net_error() == EAGAIN || Samurai::IO::Net::net_error() == EWOULDBLOCK || Samurai::IO::Net::net_error() == EINTR) {
				return 0;
			} else {
				state = SocketState::Invalid;
				close();
				if (eventHandler) eventHandler->EventError(this, Samurai::IO::Net::SocketError::SocketWrite, Samurai::IO::Net::net_error_text(Samurai::IO::Net::net_error()));
				return -1;
			}
		}

		if (ret == 0) {
			int error = 0;
			socklen_t sz = sizeof(error);
			Samurai::IO::Net::get_sockopt(sd, SOL_SOCKET, SO_ERROR, &error, &sz);
		}
	}

	if (ret > 0) noteProgress();
	if (bandwidthManager) bandwidthManager->dataSendTCP((size_t) ret);
	return ret;
}


ssize_t Samurai::IO::Net::Socket::read(char* data, size_t length) {
	if (state != SocketState::Connected
	 && state != SocketState::SSLConnected
		)
	{
		if (eventHandler) eventHandler->EventError(this, Samurai::IO::Net::SocketError::SocketRead, "Not connected");
		return 0; // nothing was read.
	}
	ssize_t ret = 0;
	if (state == SocketState::SSLConnected && tls)
	{
		Samurai::IO::Net::TlsFactory::TlsStatus status;
		ret = tls->read(data, length, status);

		switch (status) {
			case Samurai::IO::Net::TlsFactory::TlsStatus::Ok:
				if (ret > 0) noteProgress();
				return ret;

			case Samurai::IO::Net::TlsFactory::TlsStatus::WantWrite:
				toggleWriteNotifier(true);
				return 0;

			case Samurai::IO::Net::TlsFactory::TlsStatus::WantRead:
				return 0;

			case Samurai::IO::Net::TlsFactory::TlsStatus::Closed:
			case Samurai::IO::Net::TlsFactory::TlsStatus::Error:
				if (eventHandler) eventHandler->EventTLSDisconnected(this);
				state = SocketState::Invalid;
				close();
				if (eventHandler) eventHandler->EventError(this, Samurai::IO::Net::SocketError::SocketRead, "FIXME: SSL/TLS read error");
				return -1;
		}
	}
	else
	{
		ret = ::recv(sd, data, length, 0);
		if (ret == -1) {
			if (Samurai::IO::Net::net_error() == EAGAIN || Samurai::IO::Net::net_error() == EWOULDBLOCK || Samurai::IO::Net::net_error() == EINTR)
			{
				// try again later
				return 0;
			}

			state = SocketState::Invalid;
			close();
			if (eventHandler) eventHandler->EventError(this, Samurai::IO::Net::SocketError::SocketRead, Samurai::IO::Net::net_error_text(Samurai::IO::Net::net_error()));
			return 0; // nothing was read.
		}
	}
	if (ret > 0) noteProgress();
	if (bandwidthManager) bandwidthManager->dataRecvTCP((size_t) ret);
	return ret;
}


ssize_t Samurai::IO::Net::Socket::peek(char* data, size_t length) {
	if (state != SocketState::Connected
	 && state != SocketState::SSLConnected
		)
	{
		if (eventHandler) eventHandler->EventError(this, Samurai::IO::Net::SocketError::SocketRead, "Not connected");
		return 0;
	}

	if (state == SocketState::SSLConnected && tls)
	{
		Samurai::IO::Net::TlsFactory::TlsStatus status;
		ssize_t tls_ret = tls->peek(data, length, status);

		switch (status) {
			case Samurai::IO::Net::TlsFactory::TlsStatus::Ok:
				return tls_ret;

			case Samurai::IO::Net::TlsFactory::TlsStatus::WantWrite:
				toggleWriteNotifier(true);
				return 0;

			case Samurai::IO::Net::TlsFactory::TlsStatus::WantRead:
				return 0;

			case Samurai::IO::Net::TlsFactory::TlsStatus::Closed:
			case Samurai::IO::Net::TlsFactory::TlsStatus::Error:
				if (eventHandler) eventHandler->EventTLSDisconnected(this);
				state = SocketState::Invalid;
				close();
				if (eventHandler) eventHandler->EventError(this, Samurai::IO::Net::SocketError::SocketRead, "SSL/TLS peek error");
				return 0;
		}
	}

	ssize_t ret = ::recv(sd, data, length, MSG_PEEK);
	if (ret == -1) {
		if (Samurai::IO::Net::net_error() == EAGAIN || Samurai::IO::Net::net_error() == EWOULDBLOCK
			|| Samurai::IO::Net::net_error() == EINTR)
		{
			// try again later
			return 0;
		}

		state = SocketState::Invalid;
		close();
		if (eventHandler) eventHandler->EventError(this, Samurai::IO::Net::SocketError::SocketRead, Samurai::IO::Net::net_error_text(Samurai::IO::Net::net_error()));
		return 0;
	}
	return ret;
}


void Samurai::IO::Net::Socket::EventHostFound(const Samurai::IO::Net::InetAddress* resolved_addr) {
	/*
	 * The proxy's own name resolved, which is not the peer's and is not the
	 * application's business: it did not ask for a lookup and there is no
	 * SocketState it would recognise here. Carry straight on to the connect.
	 */
	if (lookup_target == LookupTarget::Proxy)
	{
		addr = std::make_unique<InetSocketAddress>(*resolved_addr, proxy.getPort());
		lookup_target = LookupTarget::Peer;
		internal_connect_addr();
		return;
	}

	addr = std::make_unique<InetSocketAddress>(*resolved_addr, port);

	const std::shared_ptr<SocketBase> keep = weak_from_this().lock();

	state = SocketState::HostFound;
	if (eventHandler) eventHandler->EventHostFound(this);
	if (autoConnectAfterLookup) connect();
}


void Samurai::IO::Net::Socket::EventHostError(Samurai::IO::Net::DNS::Resolver::Error error) {
	/* Which name failed matters to whoever has to fix it: a proxy that cannot be
	   found is a configuration error, and reporting it as the peer not being
	   found sends the reader looking in the wrong place. */
	const bool was_proxy = (lookup_target == LookupTarget::Proxy);
	lookup_target = LookupTarget::Peer;

	/*
	 * The name and the kind of failure, because a lookup is reported to somebody
	 * who has to act on it: a program resolving one name per address family -
	 * which is what a reachability check does - fails identically for either
	 * without the name, and a temporary name server error is worth trying again
	 * where a name that does not exist never is. Read before close(), which
	 * releases the address the name is held on.
	 */
	const std::string name = was_proxy ? proxy.getHost() : getPeerName();

	std::string message = was_proxy ? "the proxy" : "the host";
	if (!name.empty())
	{
		message += ' ';
		message += name;
	}
	message += " could not be resolved: ";
	message += Samurai::IO::Net::DNS::toString(error);

	state = SocketState::Invalid;
	close();
	if (eventHandler)
		eventHandler->EventError(this, Samurai::IO::Net::SocketError::HostNotFound,
		                         message.c_str());
}


/*
 * NOTE: the timer is released before the handler runs, not after.
 * internal_timeout() reports to the application, which is entitled to drop the
 * last reference to this socket - and unlike a monitor dispatch, which locks a
 * weak reference for the duration of the callback, a timer callback holds
 * nothing to keep the object alive. Touching a member afterwards is therefore a
 * use after free.
 */
void Samurai::IO::Net::Socket::EventTimeout(Samurai::Timer*) {
	/* A proxy handshake still counts as connecting: the caller has not been told
	   it is connected, and a proxy that accepted the TCP connection and then
	   said nothing would otherwise hold the socket open for good. */
	const bool connecting = (state == SocketState::Connecting
	                      || state == SocketState::ProxyHandshake);

	timer.reset();

	if (connecting) internal_timeout();
}


void Samurai::IO::Net::Socket::toggleWriteNotifier(bool toggle) {
	if (toggle)
		setMonitor(Samurai::IO::Net::SocketMonitor::Triggers::Read | Samurai::IO::Net::SocketMonitor::Triggers::Write);
	else
		setMonitor(Samurai::IO::Net::SocketMonitor::Triggers::Read);
}




bool Samurai::IO::Net::Socket::TLSInitialize(bool server) {
	if (tls) return false;

	/* TLS belongs inside the tunnel, so there has to be one first. A handler
	   that starts the handshake from EventConnected is already in that order -
	   the event is not delivered until the proxy has confirmed the peer - so
	   this only catches one started earlier, from EventConnecting say, where the
	   handshake would go to the proxy instead of through it. */
	if (state == SocketState::ProxyHandshake)
	{
		QERR("Refusing to start TLS before the proxy handshake has finished");
		return false;
	}

	tls = std::make_unique<OpenSSL>(getLoop() ? &getLoop()->tls() : nullptr);

	if (allow_untrusted) tls->setAllowUntrusted(*allow_untrusted);

	/* The name we asked for - not one derived from the connection - is the
	   only thing a certificate can meaningfully be verified against. */
	if (!server && address && !address->getHostname().empty())
		tls->setPeerName(address->getHostname());

	Samurai::IO::Net::TlsFactory::TlsStatus status = tls->initialize(server ? Samurai::IO::Net::TlsFactory::TlsOperation::Server : Samurai::IO::Net::TlsFactory::TlsOperation::Client, sd);
	return (status == Samurai::IO::Net::TlsFactory::TlsStatus::Ok);
}


void Samurai::IO::Net::Socket::TLSDeinitialize() {
	if (!tls) return;
	tls->deinitialize();
	tls.reset();
}


void Samurai::IO::Net::Socket::TLSsendHandshake() {
	if (tls && (state == SocketState::Connected || state == SocketState::SSLHandshake)) {
		state = SocketState::SSLHandshake;
		Samurai::IO::Net::TlsFactory::TlsStatus status;
		status = tls->sendHandshake();
		switch (status) {
			case Samurai::IO::Net::TlsFactory::TlsStatus::Ok:
				toggleWriteNotifier(false);
				state = SocketState::SSLConnected;
				if (eventHandler) eventHandler->EventTLSConnected(this);
				break;

			case Samurai::IO::Net::TlsFactory::TlsStatus::WantWrite:
				toggleWriteNotifier(true);
				state = SocketState::SSLHandshake; /* try again */
				break;

			case Samurai::IO::Net::TlsFactory::TlsStatus::WantRead:
				toggleWriteNotifier(false);
				state = SocketState::SSLHandshake; /* try again */
				break;

			case Samurai::IO::Net::TlsFactory::TlsStatus::Closed:
				toggleWriteNotifier(false);
				state = SocketState::Connected;
				/* wtf? */
				break;

			case Samurai::IO::Net::TlsFactory::TlsStatus::Error:
				toggleWriteNotifier(false);
				QERR("TLS handshake failed.");
				close();
				internal_error(-1);
				break;
		}
	}
}


std::optional<Samurai::IO::Net::TlsFactory::Sha256Digest> Samurai::IO::Net::Socket::TLSgetPeerCertificateSHA256() {
	if (!tls) return std::nullopt;
	return tls->getPeerCertificateSHA256();
}

std::optional<Samurai::IO::Net::TlsFactory::Negotiated> Samurai::IO::Net::Socket::TLSgetNegotiated() const {
	if (!isSecure()) return std::nullopt;
	return tls->getNegotiated();
}


void Samurai::IO::Net::Socket::TLSsendGoodbye() {
	if (tls && (state == SocketState::SSLConnected || state == SocketState::SSLBye)) {
		state = SocketState::SSLBye;
		Samurai::IO::Net::TlsFactory::TlsStatus status;
		status = tls->sendGoodbye();
		switch (status) {
			case Samurai::IO::Net::TlsFactory::TlsStatus::Ok:
				toggleWriteNotifier(false);
				state = SocketState::Connected;
				if (eventHandler) eventHandler->EventTLSDisconnected(this);
				break;

			case Samurai::IO::Net::TlsFactory::TlsStatus::WantWrite:
				toggleWriteNotifier(true);
				state = SocketState::SSLBye; /* try again */
				break;

			case Samurai::IO::Net::TlsFactory::TlsStatus::WantRead:
				toggleWriteNotifier(false);
				state = SocketState::SSLBye; /* try again */
				break;

			case Samurai::IO::Net::TlsFactory::TlsStatus::Closed:
				toggleWriteNotifier(false);
				state = SocketState::Connected;
				/* wtf? */
				break;

			case Samurai::IO::Net::TlsFactory::TlsStatus::Error:
				toggleWriteNotifier(false);
				QERR("TLS goodbye failed.");
				close();
				internal_error(-1);
				break;
		}
	}
}





/*
 * NOTE: The three functions below are the reporting API. The ssize_t
 * read()/peek()/write() overloads above delegate to them, discarding the
 * detail, and are kept for source compatibility.
 */

Samurai::IO::ReadResult Samurai::IO::Net::Socket::read(char* data, size_t length,
                                                       size_t& transferred, std::error_code& ec)
{
	transferred = 0;
	ec.clear();

	if (state != SocketState::Connected && state != SocketState::SSLConnected)
	{
		ec = Samurai::system_error(ENOTCONN);
		return Samurai::IO::ReadResult::Error;
	}

	if (state == SocketState::SSLConnected && tls)
	{
		Samurai::IO::Net::TlsFactory::TlsStatus status;
		ssize_t ret = tls->read(data, length, status);

		switch (status) {
			case Samurai::IO::Net::TlsFactory::TlsStatus::Ok:
				if (ret > 0) { transferred = (size_t) ret; noteProgress(); return Samurai::IO::ReadResult::Ok; }
				stream_end = StreamEnd::Closed;
				return Samurai::IO::ReadResult::EndOfFile;

			case Samurai::IO::Net::TlsFactory::TlsStatus::WantWrite:
				toggleWriteNotifier(true);
				return Samurai::IO::ReadResult::WouldBlock;

			case Samurai::IO::Net::TlsFactory::TlsStatus::WantRead:
				return Samurai::IO::ReadResult::WouldBlock;

			case Samurai::IO::Net::TlsFactory::TlsStatus::Closed:
				stream_end = StreamEnd::Closed;
				return Samurai::IO::ReadResult::EndOfFile;

			case Samurai::IO::Net::TlsFactory::TlsStatus::Error:
				stream_end = StreamEnd::Failed;
				ec = Samurai::system_error(EPROTO);
				return Samurai::IO::ReadResult::Error;
		}
		return Samurai::IO::ReadResult::WouldBlock;
	}

	ssize_t ret = ::recv(sd, data, length, 0);

	if (ret > 0)
	{
		transferred = (size_t) ret;
		noteProgress();
		if (bandwidthManager) bandwidthManager->dataRecvTCP(transferred);
		return Samurai::IO::ReadResult::Ok;
	}

	/* recv() returning 0 on a stream socket is an orderly shutdown by the
	   peer, which the ssize_t overload could not express. */
	if (ret == 0)
		return Samurai::IO::ReadResult::EndOfFile;

	if (Samurai::IO::Net::net_error() == EAGAIN || Samurai::IO::Net::net_error() == EWOULDBLOCK || Samurai::IO::Net::net_error() == EINTR)
		return Samurai::IO::ReadResult::WouldBlock;

	ec = Samurai::system_error(Samurai::IO::Net::net_error());
	return Samurai::IO::ReadResult::Error;
}


Samurai::IO::ReadResult Samurai::IO::Net::Socket::peek(char* data, size_t length,
                                                       size_t& transferred, std::error_code& ec)
{
	transferred = 0;
	ec.clear();

	if (state != SocketState::Connected && state != SocketState::SSLConnected)
	{
		ec = Samurai::system_error(ENOTCONN);
		return Samurai::IO::ReadResult::Error;
	}

	if (state == SocketState::SSLConnected && tls)
	{
		Samurai::IO::Net::TlsFactory::TlsStatus status;
		ssize_t tls_ret = tls->peek(data, length, status);

		switch (status) {
			case Samurai::IO::Net::TlsFactory::TlsStatus::Ok:
				if (tls_ret > 0) { transferred = (size_t) tls_ret; return Samurai::IO::ReadResult::Ok; }
				stream_end = StreamEnd::Closed;
				return Samurai::IO::ReadResult::EndOfFile;

			case Samurai::IO::Net::TlsFactory::TlsStatus::WantWrite:
				toggleWriteNotifier(true);
				return Samurai::IO::ReadResult::WouldBlock;

			case Samurai::IO::Net::TlsFactory::TlsStatus::WantRead:
				return Samurai::IO::ReadResult::WouldBlock;

			case Samurai::IO::Net::TlsFactory::TlsStatus::Closed:
				stream_end = StreamEnd::Closed;
				return Samurai::IO::ReadResult::EndOfFile;

			case Samurai::IO::Net::TlsFactory::TlsStatus::Error:
				stream_end = StreamEnd::Failed;
				ec = Samurai::system_error(EPROTO);
				return Samurai::IO::ReadResult::Error;
		}
		return Samurai::IO::ReadResult::WouldBlock;
	}

	ssize_t ret = ::recv(sd, data, length, MSG_PEEK);

	if (ret > 0) { transferred = (size_t) ret; return Samurai::IO::ReadResult::Ok; }
	if (ret == 0) return Samurai::IO::ReadResult::EndOfFile;

	if (Samurai::IO::Net::net_error() == EAGAIN || Samurai::IO::Net::net_error() == EWOULDBLOCK || Samurai::IO::Net::net_error() == EINTR)
		return Samurai::IO::ReadResult::WouldBlock;

	ec = Samurai::system_error(Samurai::IO::Net::net_error());
	return Samurai::IO::ReadResult::Error;
}


ssize_t Samurai::IO::Net::Socket::write(const char* data, size_t length, std::error_code& ec)
{
	ec.clear();

	if (state != SocketState::Connected && state != SocketState::SSLConnected)
	{
		ec = Samurai::system_error(ENOTCONN);
		return -1;
	}

	if (state == SocketState::SSLConnected && tls)
		return write(data, length);

	ssize_t ret = ::send(sd, data, length, Samurai::IO::Net::send_flags);
	if (ret >= 0)
	{
		if (ret > 0) noteProgress();
		if (bandwidthManager) bandwidthManager->dataSendTCP((size_t) ret);
		return ret;
	}

	if (Samurai::IO::Net::net_error() == EAGAIN || Samurai::IO::Net::net_error() == EWOULDBLOCK || Samurai::IO::Net::net_error() == EINTR)
		return 0;

	ec = Samurai::system_error(Samurai::IO::Net::net_error());
	return -1;
}


/* POSIX only guarantees IOV_MAX is at least 16; Linux allows 1024. Staying
   under whatever the platform allows keeps a long list from failing outright -
   the surplus buffers are left for the caller to resend. */
#if defined(IOV_MAX) && IOV_MAX < 64
#define SAMURAI_MAX_IOV IOV_MAX
#else
#define SAMURAI_MAX_IOV 64
#endif

ssize_t Samurai::IO::Net::Socket::write(std::span<const std::string_view> buffers, std::error_code& ec)
{
	ec.clear();

	if (state != SocketState::Connected && state != SocketState::SSLConnected)
	{
		ec = Samurai::system_error(ENOTCONN);
		return -1;
	}

	/* TLS has no vectored write, so the buffers go out one record at a time.
	   Stopping at the first short write keeps the partial-write contract: what
	   is reported as written is a prefix of the whole sequence. */
	if (state == SocketState::SSLConnected && tls)
	{
		ssize_t total = 0;
		for (size_t n = 0; n < buffers.size(); n++)
		{
			if (buffers[n].empty()) continue;

			ssize_t ret = write(buffers[n].data(), buffers[n].size(), ec);
			if (ret < 0)
			{
				if (total == 0) return -1;
				ec.clear();
				return total;
			}

			total += ret;
			if ((size_t) ret < buffers[n].size()) break;
		}
		return total;
	}

#ifdef SAMURAI_WINSOCK
	WSABUF vec[SAMURAI_MAX_IOV];
#else
	struct iovec vec[SAMURAI_MAX_IOV];
#endif

	size_t count = 0;
	for (size_t n = 0; n < buffers.size() && count < SAMURAI_MAX_IOV; n++)
	{
		if (buffers[n].empty()) continue;

#ifdef SAMURAI_WINSOCK
		vec[count].buf = (CHAR*) buffers[n].data();
		vec[count].len = (ULONG) buffers[n].size();
#else
		vec[count].iov_base = (void*) buffers[n].data();
		vec[count].iov_len = buffers[n].size();
#endif
		count++;
	}

	if (!count) return 0;

#ifdef SAMURAI_WINSOCK
	DWORD sent = 0;
	int ret = WSASend(sd, vec, (DWORD) count, &sent, 0, nullptr, nullptr);
	if (ret == 0)
	{
		if (sent > 0) noteProgress();
		if (bandwidthManager) bandwidthManager->dataSendTCP((size_t) sent);
		return (ssize_t) sent;
	}
#else
	struct msghdr msg;
	memset(&msg, 0, sizeof(msg));
	msg.msg_iov = vec;
	msg.msg_iovlen = count;

	ssize_t ret = ::sendmsg(sd, &msg, Samurai::IO::Net::send_flags);
	if (ret >= 0)
	{
		if (ret > 0) noteProgress();
		if (bandwidthManager) bandwidthManager->dataSendTCP((size_t) ret);
		return ret;
	}
#endif

	if (Samurai::IO::Net::net_error() == EAGAIN || Samurai::IO::Net::net_error() == EWOULDBLOCK || Samurai::IO::Net::net_error() == EINTR)
		return 0;

	ec = Samurai::system_error(Samurai::IO::Net::net_error());
	return -1;
}


ssize_t Samurai::IO::Net::Socket::write(std::span<const std::string_view> buffers)
{
	std::error_code ec;
	ssize_t ret = write(buffers, ec);
	return (ret < 0) ? 0 : ret;
}

// eof
