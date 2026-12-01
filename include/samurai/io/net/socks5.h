/*
 * Copyright (C) 2026 Jan Vidar Krey, janvidar@extatic.org
 * See the file "COPYING" for licensing details.
 */

#ifndef HAVE_SAMURAI_SOCKS5_H
#define HAVE_SAMURAI_SOCKS5_H

#include <samurai/samurai.h>
#include <samurai/io/net/inetaddress.h>
#include <samurai/io/net/proxyhandshake.h>

#include <string>

namespace Samurai {
namespace IO {
namespace Net {

/**
 * The SOCKS5 negotiation as a codec: bytes in, bytes out, no socket.
 *
 * Kept apart from Socket so that the wire format can be tested without a
 * connection to test it over - a reply arriving one byte at a time is the case
 * that breaks a parser, and it is tedious to arrange through a real proxy.
 *
 * The sequence is a greeting, optionally a username/password exchange, then one
 * request and one reply. Each reply's length is known from its first bytes, so
 * wanted() is always exactly what the grammar needs next.
 */
class Socks5Handshake final : public ProxyHandshake {
	public:
		/**
		 * The commands this speaks.
		 *
		 * CONNECT is RFC 1928. Resolve and ResolvePtr are Tor's extensions,
		 * which return an answer instead of opening a stream.
		 *
		 * BIND (0x02) and UDP ASSOCIATE (0x03) are absent deliberately, not for
		 * want of time: a command that cannot be named cannot be sent, so there
		 * is no path by which a datagram or an inbound connection is arranged
		 * through the proxy. Tor implements neither in any case.
		 */
		enum class Command : uint8_t
		{
			Connect    = 0x01,
			Resolve    = 0xF0,
			ResolvePtr = 0xF1
		};

		/**
		 * @param target for Connect and Resolve, the peer's name or address
		 *        literal, which is sent as it was given and never resolved
		 *        here. For ResolvePtr, an address literal.
		 * @param port the peer's port. Ignored by the two lookup commands,
		 *        which the protocol still requires a port field for.
		 *
		 * A target that cannot be encoded leaves getStatus() at Status::Failed
		 * and produces no bytes at all: over 255 bytes (which is what the single
		 * length octet in front of a name can express), empty, or - for
		 * ResolvePtr - not an address literal.
		 */
		Socks5Handshake(const ProxySettings& proxy, Command command,
		                const std::string& target, uint16_t port);

		void consumeOutgoing(size_t length) override;
		size_t wanted() const override;
		Status feed(const char* data, size_t length, size_t& consumed) override;

		struct Result
		{
			/** The REP octet. Zero on success. */
			uint8_t reply = 0;

			/**
			 * BND.ADDR and BND.PORT, or - for a lookup command - the answer.
			 *
			 * For CONNECT this is the proxy's own bound address and not the
			 * peer's: Tor answers 0.0.0.0, and a proxy that answers something
			 * else is describing its own end of the connection. Nothing should
			 * treat it as where the peer is.
			 */
			InetAddress address;
			/** An ATYP=3 reply, which is what RESOLVE_PTR answers with. */
			std::string name;
			uint16_t port = 0;
		};

		const Result& getResult() const { return result; }

		/** The reply code an unsuccessful exchange returned, or 0. */
		uint8_t getReplyCode() const { return result.reply; }

	private:
		enum class Step
		{
			MethodReply,   /**<< VER METHOD */
			AuthReply,     /**<< VER STATUS */
			ReplyHead,     /**<< VER REP RSV ATYP */
			ReplyAddrLen,  /**<< the length octet of an ATYP=3 address */
			ReplyAddr,     /**<< the address itself */
			ReplyPort      /**<< BND.PORT */
		};

		void encodeGreeting();
		void encodeAuth();
		bool encodeRequest();
		void expect(Step next, size_t bytes);
		bool consumeStep(const char* data, size_t length);

		ProxySettings settings;
		Command command;
		std::string target;
		uint16_t target_port;

		Step step = Step::MethodReply;

		/*
		 * The request, encoded once in the constructor so that one that cannot
		 * be expressed is refused before the proxy has been contacted - and, in
		 * particular, before it has been told the peer's name. It is not queued
		 * behind the greeting: the proxy may answer the greeting by demanding
		 * credentials, and a request sent before that exchange would be read as
		 * part of it.
		 */
		std::string request;

		/* Partial steps accumulate here. Never larger than the longest single
		   step, because the driver reads no more than wanted(). */
		std::string in;
		size_t need = 0;

		/* Which method the proxy chose, kept so that the reply parser knows
		   whether an authentication exchange still has to happen. */
		uint8_t method = 0;
		/* ATYP of the reply, and the address length it implies. */
		uint8_t reply_atyp = 0;

		Result result;
};

}
}
}

#endif // HAVE_SAMURAI_SOCKS5_H
