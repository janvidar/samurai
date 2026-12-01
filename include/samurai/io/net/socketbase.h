/*
 * Copyright (C) 2001-2026 Jan Vidar Krey, janvidar@extatic.org
 * See the file "COPYING" for licensing details.
 */

#ifndef HAVE_SAMURAI_SOCKETBASE_H
#define HAVE_SAMURAI_SOCKETBASE_H

#include <samurai/io/net/socketglue.h>

#include <memory>
#include <samurai/error.h>
#include <samurai/io/net/socketmonitor.h>

namespace Samurai { class EventLoop; }

namespace Samurai {
namespace IO {
namespace Net {
class BandwidthManager;
class EventHandler;
class SocketMonitor;
class SocketAddress;
class InetAddress;

enum class SocketState
{
	Disconnected,
	HostLookup,
	HostFound,
	Connecting,
	Connected,
	Disconnecting,
	Listening,
	/* Connected to a proxy and negotiating with it, which covers the whole
	   SOCKS5 exchange the way SSLHandshake covers the whole TLS one. A socket
	   here is not usable yet: the application has not been told it is connected,
	   because end to end there is nothing to write to. */
	ProxyHandshake,
	SSLHandshake,
	SSLConnected,
	SSLBye,
	Invalid
};

enum class SocketError
{
	ConnectionTimeout,
	ConnectionRefused,
	HostUnreachable,
	HostDown,
	HostNotFound,
	NetDown,
	NetUnreachable,
	SocketRead,
	SocketWrite,
	SocketAccept,
	/* A proxy refused the request: it would not authenticate us, or its policy
	   forbids the peer we asked for. Distinct from ConnectionRefused, which is
	   the peer refusing, because only one of the two is worth retrying against
	   a different peer. */
	ProxyAuthFailed,
	ProxyRefused,
	/* The proxy answered with something other than the protocol asked of it. */
	ProxyProtocol,
	SocketUnknown
};

/**
 * The base for Socket and ServerSocket.
 * This class is not interresting for anything else.
 */
/*
 * Sockets are owned through std::shared_ptr so that the socket monitor can
 * hold a weak reference and detect that an owner has released a socket rather
 * than dispatching an event to freed memory. Construction therefore goes
 * through the create() factory on each concrete socket class; the constructors
 * are protected so that a raw `new Socket` cannot produce an object that
 * shared_from_this() would reject.
 */
class SocketBase : public std::enable_shared_from_this<SocketBase> {
	public:
		enum class SocketType { Stream, Datagram };
		
		SocketBase(Samurai::EventLoop& loop, const Samurai::IO::Net::InetAddress& addr, uint16_t port, SocketType = SocketType::Stream);
		SocketBase(Samurai::EventLoop& loop, socket_t sd_, const Samurai::IO::Net::SocketAddress& addr, SocketType = SocketType::Stream);
		SocketBase(Samurai::EventLoop& loop, const Samurai::IO::Net::SocketAddress& addr, SocketType = SocketType::Stream);
		explicit SocketBase(Samurai::EventLoop& loop, SocketType = SocketType::Stream);
		virtual ~SocketBase();

		/** The loop this socket was made on; null once that loop has gone. */
		Samurai::EventLoop* getLoop() const { return loop; }

		/* Releases raw pointers in its destructor, so the implicit copy
		 * operations would release them a second time. */
		SocketBase(const SocketBase&) = delete;
		SocketBase& operator=(const SocketBase&) = delete;
		
		socket_t getFD() const { return sd; }
		
		/**
		 * Bind the socket to the given local address.
		 */
		bool bind(SocketAddress* localaddr);
		bool bind(SocketAddress* localaddr, std::error_code& ec);
		
		/**
		 * Set the socket as as a non-blocking socket (asynchronous)
		 * if toggle is true. Otherwise blocking.
		 */
		bool setNonBlocking(bool toggle);
		bool setNonBlocking(bool toggle, std::error_code& ec);
		
		/**
		 * Set socket address as reusable. This means we don't have to wait TIME_WAIT 
		 * when we shutdown until we can restart a server at the same address again.
		 */
		bool setReuseAddress(bool toggle);
		bool setReuseAddress(bool toggle, std::error_code& ec);
		bool setReusePort(bool toggle);
		bool setReusePort(bool toggle, std::error_code& ec);

		/**
		 * Whether a socket bound to the IPv6 wildcard carries IPv4 as well.
		 *
		 * Off by default on some systems and on by default on others, which is
		 * why anything binding both wildcards has to say: with it off, "::" also
		 * takes every IPv4 address, and the bind of "0.0.0.0" that follows fails
		 * with the address already in use. Turning it on gives one socket per
		 * family, each answering for its own, which is the arrangement a caller
		 * can reason about on every platform.
		 *
		 * Set it before bind(); afterwards the kernel has already decided. Fails
		 * on a socket that is not IPv6, which is not an error worth handling -
		 * ask only where the address is one.
		 */
		bool setV6Only(bool toggle);
		bool setV6Only(bool toggle, std::error_code& ec);

		/**
		 * Get the local address part of the socket.
		 */
		const InetAddress* getLocalAddress() const;
		
		/**
		 * Get the local port address of the socket
		 */
		uint16_t getLocalPort() const;

		/**
		 * Get the remote address part of a connected socket.
		 */
		const InetAddress* getAddress() const;
		
		/**
		 * Get the remote portpart of a connected socket.
		 */
		uint16_t getPort() const;
		
		/**
		 * Toggle keepalive for a TCP socket.
		 */
		bool setKeepAlive(bool toggle);
		bool setKeepAlive(bool toggle, std::error_code& ec);

		/**
		 * Set the send buffer size.
		 * @return true if success.
		 */
		bool setSendBufferSize(size_t size);
		bool setSendBufferSize(size_t size, std::error_code& ec);
		
		/**
		 * Get the send buffer size.
		 */
		size_t getSendBufferSize() const;
		
		/**
		 * Set the receive buffer size.
		 * @return true if success
		 */
		bool setReceiveBufferSize(size_t size);
		bool setReceiveBufferSize(size_t size, std::error_code& ec);
		
		/**
		 * Get the receive buffer size.
		 */
		size_t getReceiveBufferSize() const;

		/**
		 * Returns the IP layer time to live which is
		 * set for the current socket descriptor.
		 */
		uint8_t getTimeToLive() const;
		
		/**
		 * Specifies an IP layer time to live for the given socket descriptor.
		 */
		bool setTimeToLive(uint8_t ttl);
		bool setTimeToLive(uint8_t ttl, std::error_code& ec);

		/**
		 * Restrict an Version::IPv6 socket to Version::IPv6, or allow it to accept Version::IPv4-mapped
		 * connections as well. Without this the behaviour is whatever the
		 * platform defaults to, which differs between Linux and the BSDs.
		 */
		bool setIPv6Only(bool toggle);
		bool setIPv6Only(bool toggle, std::error_code& ec);

		/**
		 * Close the socket.
		 */
		void close();
		
		bool isMonitored() { return monitored; }
		SocketMonitor::Triggers getMonitorTrigger() const { return monitor_trigger; }

		void setMonitor(SocketMonitor::Triggers trigger);
		void disableMonitor();

		/**
		 * How many times this socket has actually moved data.
		 *
		 * Only the number's changing means anything; what it counts is bytes for
		 * a stream, datagrams for one of those, and connections for a listener.
		 * The monitor reads it either side of a callback to tell a dispatch that
		 * did something from one that did not - see SocketMonitor::dispatch() -
		 * because every backend here is level triggered, so a descriptor whose
		 * handler answers a readiness report by doing nothing is reported again
		 * immediately and for as long as the condition lasts.
		 *
		 * Deliberately not bumped by peek(): looking at what has arrived without
		 * taking it off the socket is the one operation that can be repeated
		 * forever without getting anywhere.
		 */
		uint64_t getProgress() const { return progress; }

	protected:
		/** Record that the operation just performed moved something. */
		void noteProgress() { progress++; }

		/**
		 * Called by create() once the object is owned by a shared_ptr.
		 * Anything needing shared_from_this() - registering with the socket
		 * monitor above all - has to happen here rather than in a
		 * constructor, where no shared_ptr exists yet.
		 */
		virtual void initialize() { }

		/**
		 * Act on a readiness event from the socket monitor.
		 *
		 * Each socket class knows what its own states mean, so it answers a
		 * readiness event for itself rather than having the monitor branch on
		 * its state.
		 *
		 * @param trig see SocketMonitor::Triggers (ORed)
		 */
		virtual void handleMonitorEvent(SocketMonitor::Triggers trig) { (void) trig; }

		/**
		 * Input already buffered above the descriptor, which a readiness poll
		 * cannot see.
		 *
		 * Only a TLS socket ever has any: reading one record decrypts all of
		 * it, so the descriptor can be drained while application data remains
		 * to be handed out. The monitor uses this to decide whether it may
		 * block, and which sockets are readable regardless of what the
		 * operating system says.
		 */
		virtual size_t bufferedInput() const { return 0; }

		/**
		 * Create socket and return true if the call succeeded.
		 * This basically call socket()
		 * If tcp is true then a TCP stream is created,
		 * otherwise udp is assumed.
		 */
		bool createDescriptor(int af);
		bool isIPv6() const;
		
		void setState(SocketState state);

	protected:
		socket_t sd;
		std::unique_ptr<Samurai::IO::Net::SocketAddress> addr;
		SocketState state;

		/*
		 * Where getAddress() and getLocalAddress() keep the object they hand
		 * out. They are separate because both return a pointer the caller may
		 * still be holding when the other is called; sharing one would make
		 * each call silently rewrite the other's result.
		 */
		mutable std::unique_ptr<InetAddress> ia;
		mutable std::unique_ptr<InetAddress> local_ia;

		SocketMonitor::Triggers monitor_trigger;
		bool monitored;
		uint64_t progress;
		SocketType type;
		Samurai::IO::Net::BandwidthManager* bandwidthManager;

	private:
		Samurai::EventLoop* loop;

		/* By a loop going before this socket: nothing of it may be touched again. */
		void detachFromLoop();

	friend class SocketMonitor;
	friend class Samurai::EventLoop;
};

}
}
}

#endif // HAVE_SAMURAI_SOCKETBASE_H
