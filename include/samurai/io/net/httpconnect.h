/*
 * Copyright (C) 2026 Jan Vidar Krey, janvidar@extatic.org
 * See the file "COPYING" for licensing details.
 */

#ifndef HAVE_SAMURAI_HTTPCONNECT_H
#define HAVE_SAMURAI_HTTPCONNECT_H

#include <samurai/io/net/proxyhandshake.h>

#include <string>

namespace Samurai {
namespace IO {
namespace Net {

/**
 * A tunnel asked of an HTTP proxy: CONNECT, RFC 9110 section 9.3.6.
 *
 * One request and one reply, where any 2xx is a tunnel and everything after the
 * blank line that ends the reply's head belongs to the peer, whatever
 * Content-Length or Transfer-Encoding the head claims.
 *
 * Credentials go out with the request, as Basic, rather than after a 407: it is
 * the only scheme implemented, so waiting to be asked would cost a connection
 * and change nothing.
 */
class HttpConnectHandshake final : public ProxyHandshake {
	public:
		/**
		 * A target that cannot be written as an authority, or that
		 * ProxySettings::allowsTarget() refuses, leaves getStatus() at
		 * Status::Failed and produces no bytes at all.
		 */
		HttpConnectHandshake(const ProxySettings& proxy, const std::string& target, uint16_t port);

		void consumeOutgoing(size_t length) override;
		size_t wanted() const override;
		Status feed(const char* data, size_t length, size_t& consumed) override;

		/** The status code the proxy answered with, or 0. */
		unsigned getStatusCode() const { return code; }

		/** The most a proxy may send before its answer ends, interim replies included. */
		static constexpr size_t MAX_REPLY = 16 * 1024;

	private:
		void endOfLine();
		void endOfHead();

		bool has_credentials;

		/* The line being read, and whether the status line has been. */
		std::string line;
		bool have_status = false;
		size_t received = 0;
		unsigned code = 0;
};

}
}
}

#endif // HAVE_SAMURAI_HTTPCONNECT_H
