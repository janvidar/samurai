/*
 * Copyright (C) 2026 Jan Vidar Krey, janvidar@extatic.org
 * See the file "COPYING" for licensing details.
 */

#ifndef HAVE_SAMURAI_PROXYHANDSHAKE_H
#define HAVE_SAMURAI_PROXYHANDSHAKE_H

#include <samurai/samurai.h>
#include <samurai/io/net/proxy.h>
#include <samurai/io/net/socketbase.h>

#include <memory>
#include <string>
#include <string_view>
#include <system_error>

namespace Samurai {
namespace IO {
namespace Net {

/**
 * A negotiation with a proxy as a codec: bytes in, bytes out, no socket.
 *
 * Socks5Handshake and HttpConnectHandshake are the two there are. Drive either
 * by alternating on getStatus(), as proxy_pump() does:
 *
 *     while (true) {
 *         if (status == Status::NeedWrite) {
 *             n = send(outgoing());        // partial writes are normal
 *             handshake.consumeOutgoing(n);
 *             if (handshake.getStatus() == Status::NeedWrite) return;  // more later
 *         }
 *         if (status == Status::NeedRead) {
 *             n = recv(buf, handshake.wanted());   // at most wanted(), see below
 *             status = handshake.feed(buf, n, consumed);
 *             continue;
 *         }
 *         break;                           // Done or Failed
 *     }
 */
class ProxyHandshake {
	public:
		enum class Status
		{
			NeedWrite,  /**<< outgoing() has bytes that have not gone out */
			NeedRead,   /**<< waiting for at most wanted() bytes */
			Done,       /**<< the proxy answered, and the answer was yes */
			Failed      /**<< see getError() */
		};

		virtual ~ProxyHandshake() = default;

		/** The handshake 'proxy' needs to open a stream to 'target'; null for no proxy. */
		static std::unique_ptr<ProxyHandshake> connect(const ProxySettings& proxy,
		                                               const std::string& target, uint16_t port);

		Status getStatus() const { return status; }

		/** Bytes still waiting to go out. Empty unless NeedWrite. */
		std::string_view outgoing() const;

		/** Retire bytes that were accepted by the socket. */
		virtual void consumeOutgoing(size_t length) = 0;

		/**
		 * The most that may be read next, and never past the proxy's last byte.
		 *
		 * Reading further would swallow bytes belonging to the peer rather than
		 * to the proxy: an accepted CONNECT is routinely followed in the same
		 * segment by the target's first bytes, and there is nowhere to hand them
		 * back to - a socket that has just finished a handshake has no buffer
		 * above its descriptor. Bounding the read costs some extra recv() calls
		 * per connection and removes the whole question.
		 *
		 * Zero when the status is not NeedRead.
		 */
		virtual size_t wanted() const = 0;

		/**
		 * Feed what arrived.
		 *
		 * @param consumed set to the bytes taken, which is 'length' whenever the
		 *        caller honoured wanted(). Anything left over belongs to the
		 *        peer and has not been looked at.
		 */
		virtual Status feed(const char* data, size_t length, size_t& consumed) = 0;

		/**
		 * What went wrong, translated into the vocabulary a socket handler
		 * already branches on. Only meaningful once the status is Failed.
		 */
		SocketError getError(const char*& message) const;

		/**
		 * The proxy hung up before the exchange finished.
		 *
		 * Reported as a proxy fault rather than as a closed connection, because
		 * a closed connection would say the peer had been reached. It had not:
		 * the proxy never confirmed it.
		 */
		void closed();

		/** The most bytes wanted() ever asks for: SOCKS5's 255-byte name and its
		 *  length octet. A driver can size one buffer from this. */
		static constexpr size_t MAX_STEP = 256;

	protected:
		ProxyHandshake() = default;
		ProxyHandshake(const ProxyHandshake&) = default;
		ProxyHandshake& operator=(const ProxyHandshake&) = default;

		void queue(const std::string& bytes);
		void fail(SocketError code, const char* message);

		Status status = Status::NeedWrite;

		std::string out;
		size_t out_sent = 0;

	private:
		SocketError error = SocketError::SocketUnknown;
		const char* error_message = "";
};

/**
 * Move a handshake along over a descriptor as far as it will go, then stop.
 *
 * Shared by Socket, which negotiates a tunnel, and SocksResolver, which asks the
 * same proxy a question instead. Only the shuffling of bytes is here: what to do
 * about the outcome differs between the two, and stays with them.
 *
 * Uses send() and recv() rather than Socket's own read() and write(), which
 * refuse unless the socket is Connected - which it deliberately is not yet - and
 * would account these bytes as payload when they are setup.
 *
 * @param want_write set when bytes are still queued that the socket would not
 *        take, so the caller can arm its write notifier.
 * @param ec set when the descriptor itself failed. A proxy that hung up is not
 *        a descriptor failure: it comes back as Status::Failed, with
 *        ProxyHandshake::getError() explaining it.
 * @return the status the handshake stopped at. NeedRead means it is waiting for
 *         the socket to become readable again.
 */
ProxyHandshake::Status proxy_pump(ProxyHandshake& handshake, socket_t sd,
                                  bool& want_write, std::error_code& ec);

}
}
}

#endif // HAVE_SAMURAI_PROXYHANDSHAKE_H
