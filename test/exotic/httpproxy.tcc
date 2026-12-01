/*
 * Copyright (C) 2026 Jan Vidar Krey, janvidar@extatic.org
 * See the file "COPYING" for licensing details.
 */

#include <samurai/eventloop.h>
#include <samurai/io/net/dns/resolver-socks.h>
#include <samurai/io/net/http/client.h>
#include <samurai/io/net/httpconnect.h>
#include <samurai/io/net/proxy.h>
#include <samurai/io/net/serversocket.h>
#include <samurai/io/net/socket.h>
#include <samurai/io/net/socketaddress.h>
#include <samurai/io/net/tlsfactory.h>
#include <samurai/io/net/url.h>

#include "testkeys.h"

#include <algorithm>
#include <chrono>
#include <memory>
#include <string>
#include <vector>

static std::unique_ptr<Samurai::EventLoop> loop;

EXO_SETUP({
	loop = std::make_unique<Samurai::EventLoop>();
	return loop->isValid() ? 1 : 0;
});

EXO_TEARDOWN({
	loop.reset();
	return 1;
});


/*
 * An HTTP proxy, at three levels, as socks5.tcc does for SOCKS5: the CONNECT
 * codec with no socket, a Socket tunnelling through a stub proxy on the loopback,
 * and HTTP::Client, which tunnels for https and has the proxy fetch http.
 *
 * Peers are names under .invalid (RFC 2606), so reaching one at all shows that
 * nothing resolved it here.
 */

namespace {

using Samurai::IO::Net::HttpConnectHandshake;
using Samurai::IO::Net::InetSocketAddress;
using Samurai::IO::Net::ProxyHandshake;
using Samurai::IO::Net::ProxySettings;
using Samurai::IO::Net::Socket;
using Samurai::IO::Net::SocketError;
using Samurai::IO::Net::URL;
using Samurai::IO::Net::HTTP::Client;
using Status = ProxyHandshake::Status;
using HttpStatus = Samurai::IO::Net::HTTP::Status;

const std::string OK_REPLY = "HTTP/1.1 200 Connection established\r\n\r\n";
const std::string PAGE = "HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\nhello";

struct ProxyDefaultGuard
{
	ProxySettings saved;
	ProxyDefaultGuard() : saved(ProxySettings::getDefault()) { }
	~ProxyDefaultGuard() { ProxySettings::setDefault(saved); }

	ProxyDefaultGuard(const ProxyDefaultGuard&) = delete;
	ProxyDefaultGuard& operator=(const ProxyDefaultGuard&) = delete;
};

template<typename Fn>
bool pump(Fn done, int timeout_ms = 5000)
{
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
	while (!done())
	{
		if (std::chrono::steady_clock::now() > deadline) return done();
		loop->wait(10);
	}
	return true;
}

ProxySettings proxyWith(const std::string& user, const std::string& password)
{
	ProxySettings proxy = ProxySettings::http("127.0.0.1", 3128);
	proxy.setCredentials(user, password);
	return proxy;
}

std::string requestFor(const ProxySettings& proxy, const std::string& target, uint16_t port)
{
	return std::string(HttpConnectHandshake(proxy, target, port).outgoing());
}

/** What became of a reply, read as a driver reads it: never more than wanted(). */
struct Outcome
{
	Status status = Status::NeedRead;
	SocketError error = SocketError::SocketUnknown;
	unsigned code = 0;
	size_t taken = 0;
};

Outcome answer(const std::string& reply, size_t at_most = ProxyHandshake::MAX_STEP,
               const ProxySettings& proxy = ProxySettings::http("127.0.0.1", 3128))
{
	HttpConnectHandshake handshake(proxy, "example.com", 443);
	handshake.consumeOutgoing(handshake.outgoing().size());

	Outcome out;
	while (handshake.getStatus() == Status::NeedRead && out.taken < reply.size())
	{
		const size_t step = std::min({handshake.wanted(), at_most, reply.size() - out.taken});
		if (!step || step > ProxyHandshake::MAX_STEP) break;

		size_t consumed = 0;
		handshake.feed(reply.data() + out.taken, step, consumed);
		/* What was read, not what was used: a socket has lost all of it. */
		out.taken += step;
	}

	const char* message = "";
	out.status = handshake.getStatus();
	out.error = handshake.getError(message);
	out.code = handshake.getStatusCode();
	return out;
}

bool failsWith(const std::string& reply, SocketError error)
{
	const Outcome out = answer(reply);
	return out.status == Status::Failed && out.error == error;
}

/* ------------------------------------------------------------------------- */
/* The CONNECT codec                                                          */
/* ------------------------------------------------------------------------- */

EXO_TEST(httpproxy_the_request_names_the_peer_and_its_port,
{
	return requestFor(ProxySettings::http("127.0.0.1", 3128), "example.com", 443)
		== "CONNECT example.com:443 HTTP/1.1\r\nHost: example.com:443\r\n\r\n";
});

EXO_TEST(httpproxy_an_ipv6_peer_is_bracketed,
{
	return requestFor(ProxySettings::http("127.0.0.1", 3128), "2001:db8::1", 443)
		.compare(0, 34, "CONNECT [2001:db8::1]:443 HTTP/1.1") == 0;
});

EXO_TEST(httpproxy_credentials_go_out_as_basic,
{
	/* RFC 7617's own example, and one of each length base64 pads differently. */
	return requestFor(proxyWith("Aladdin", "open sesame"), "example.com", 443)
			.find("\r\nProxy-Authorization: Basic QWxhZGRpbjpvcGVuIHNlc2FtZQ==\r\n") != std::string::npos
		&& proxyWith("a", "b").getBasicAuthorization() == "Basic YTpi"
		&& proxyWith("a", "bc").getBasicAuthorization() == "Basic YTpiYw=="
		&& proxyWith("a", "bcd").getBasicAuthorization() == "Basic YTpiY2Q=";
});

EXO_TEST(httpproxy_a_peer_that_would_alter_the_request_produces_no_bytes,
{
	const std::vector<std::string> names = {
		"", "a b", "a\r\nX-Injected: 1", "a\n", "a/b", "user@host", "host:80", "[::1", "a%00b",
		"a?b", "a#b", "caf\xc3\xa9.example", std::string("a\0b", 3), std::string(256, 'a')
	};

	for (const std::string& name : names)
	{
		HttpConnectHandshake handshake(ProxySettings::http("127.0.0.1", 3128), name, 443);
		if (handshake.getStatus() != Status::Failed || !handshake.outgoing().empty()) return false;
	}
	return requestFor(ProxySettings::http("127.0.0.1", 3128), "example.com", 0).empty();
});

EXO_TEST(httpproxy_a_private_peer_is_refused_unless_allowed,
{
	ProxySettings proxy = ProxySettings::http("127.0.0.1", 3128);
	for (const char* name : {"10.0.0.1", "127.0.0.1", "::1", "fe80::1", "localhost", "printer.local"})
		if (!requestFor(proxy, name, 443).empty()) return false;

	proxy.setAllowPrivateTargets(true);
	return !requestFor(proxy, "10.0.0.1", 443).empty()
		&& !requestFor(proxy, "localhost", 443).empty();
});

EXO_TEST(httpproxy_any_2xx_is_a_tunnel,
{
	for (const char* line : {"HTTP/1.1 200 OK", "HTTP/1.0 200 Connection established",
	                         "HTTP/1.1 204", "HTTP/1.1 299 "})
		if (answer(std::string(line) + "\r\n\r\n").status != Status::Done) return false;
	return true;
});

/*
 * The property everything else rests on: a byte taken past the blank line is one
 * the peer sent and nobody will ever see. With and without fields, with either
 * line end, after an interim reply, and whatever the peer says first. Each is
 * tried an odd and an even number of bytes in, since reads come in twos.
 */
EXO_TEST(httpproxy_nothing_is_read_past_the_end_of_the_reply,
{
	const std::vector<std::string> heads = {
		OK_REPLY,
		"HTTP/1.1 200\r\n\r\n",
		"HTTP/1.1 200\n\n",
		"HTTP/1.1 200 OK\n\r\n",
		"HTTP/1.1 200 OK\r\n\n",
		"HTTP/1.1 200 OK\r\nVia: 1.1 proxy\r\nX: y\r\n\r\n",
		"HTTP/1.1 200 OK\nVia: 1.1 proxy\n\n",
		"HTTP/1.1 200 OK\r\nContent-Length: 7\r\nTransfer-Encoding: chunked\r\n\r\n",
		"HTTP/1.1 100 Continue\r\n\r\nHTTP/1.1 200 OK\r\n\r\n",
		"HTTP/1.1 103\n\nHTTP/1.1 200\n\n"
	};

	std::vector<std::string> padded;
	for (const std::string& head : heads)
		for (const char* pad : {"", " ", " x"})
			padded.push_back(std::string(head).insert(head.rfind("200") + 3, pad));

	for (const std::string& head : padded)
	{
		for (const std::string& peer : {std::string("\n\n\n\n"), std::string("\r\n\r\n"), std::string("HTTP/1.1 500\r\n\r\n")})
		{
			for (const size_t at_most : {size_t(1), size_t(2), size_t(3), ProxyHandshake::MAX_STEP})
			{
				const Outcome out = answer(head + peer, at_most);
				if (out.status != Status::Done || out.taken != head.size()) return false;
			}
		}
	}
	return true;
});

EXO_TEST(httpproxy_bytes_past_the_reply_are_left_even_when_offered,
{
	HttpConnectHandshake handshake(ProxySettings::http("127.0.0.1", 3128), "example.com", 443);
	handshake.consumeOutgoing(handshake.outgoing().size());

	const std::string both = OK_REPLY + "peer";
	size_t consumed = 0;
	return handshake.feed(both.data(), both.size(), consumed) == Status::Done
		&& consumed == OK_REPLY.size() && handshake.wanted() == 0;
});

EXO_TEST(httpproxy_a_request_written_in_pieces_is_not_answered_early,
{
	HttpConnectHandshake handshake(ProxySettings::http("127.0.0.1", 3128), "example.com", 443);
	const size_t whole = handshake.outgoing().size();

	for (size_t n = 0; n + 1 < whole; n++)
	{
		handshake.consumeOutgoing(1);
		if (handshake.getStatus() != Status::NeedWrite || handshake.wanted() != 0) return false;
	}
	handshake.consumeOutgoing(1);
	return handshake.getStatus() == Status::NeedRead && handshake.outgoing().empty();
});

EXO_TEST(httpproxy_each_refusal_maps_to_its_own_error,
{
	return failsWith("HTTP/1.1 407 Proxy Authentication Required\r\n\r\n", SocketError::ProxyAuthFailed)
		&& failsWith("HTTP/1.1 403 Forbidden\r\n\r\n", SocketError::ProxyRefused)
		&& failsWith("HTTP/1.1 405 No\r\n\r\n", SocketError::ProxyRefused)
		&& failsWith("HTTP/1.1 302 Found\r\nLocation: http://login/\r\n\r\n", SocketError::ProxyRefused)
		&& failsWith("HTTP/1.1 502 Bad Gateway\r\n\r\n", SocketError::HostUnreachable)
		&& failsWith("HTTP/1.1 503 No\r\n\r\n", SocketError::HostUnreachable)
		&& failsWith("HTTP/1.1 504 No\r\n\r\n", SocketError::ConnectionTimeout)
		&& failsWith("HTTP/1.1 101 Switching Protocols\r\n\r\n", SocketError::ProxyProtocol)
		&& failsWith("HTTP/1.1 999 No\r\n\r\n", SocketError::ProxyProtocol)
		&& answer("HTTP/1.1 403 Forbidden\r\n\r\n").code == 403;
});

EXO_TEST(httpproxy_what_is_not_http_is_refused,
{
	for (const char* reply : {"HTTP/2 200 OK\r\n\r\n", "HTTP/1.1 20x OK\r\n\r\n", "HTTP/1.1 2000 OK\r\n\r\n",
	                          "HTTP/1.1  200 OK\r\n\r\n", "HTTP/1.1 20\r\n\r\n", "\r\nHTTP/1.1 200 OK\r\n\r\n",
	                          "SSH-2.0-OpenSSH_9.6\r\n"})
		if (!failsWith(reply, SocketError::ProxyProtocol)) return false;

	/* A SOCKS5 proxy's first byte is enough: it will never end a line. */
	return failsWith("\x05", SocketError::ProxyProtocol);
});

EXO_TEST(httpproxy_a_reply_without_an_end_is_given_up_on,
{
	const std::string interim = "HTTP/1.1 100 Continue\r\n\r\n";
	std::string interims;
	while (interims.size() <= HttpConnectHandshake::MAX_REPLY) interims += interim;

	return failsWith("HTTP/1.1 200 " + std::string(HttpConnectHandshake::MAX_REPLY, 'a'), SocketError::ProxyProtocol)
		&& failsWith(interims, SocketError::ProxyProtocol);
});

EXO_TEST(httpproxy_a_proxy_that_hangs_up_is_the_proxys_fault,
{
	HttpConnectHandshake handshake(ProxySettings::http("127.0.0.1", 3128), "example.com", 443);
	handshake.closed();

	const char* message = "";
	return handshake.getStatus() == Status::Failed
		&& handshake.getError(message) == SocketError::ProxyProtocol && *message;
});

/* ------------------------------------------------------------------------- */
/* ProxySettings                                                              */
/* ------------------------------------------------------------------------- */

EXO_TEST(httpproxy_settings_parse_from_a_url,
{
	const ProxySettings p = ProxySettings::fromString("http://proxy.example.com:3128");
	const ProxySettings bare = ProxySettings::fromString("HTTP://proxy.example.com");

	return p.getKind() == ProxySettings::Kind::Http
		&& p.getHost() == "proxy.example.com" && p.getPort() == 3128 && !p.hasCredentials()
		&& bare.getKind() == ProxySettings::Kind::Http && bare.getPort() == 80
		&& ProxySettings::fromString("127.0.0.1:3128").getKind() == ProxySettings::Kind::Socks5;
});

EXO_TEST(httpproxy_settings_decode_credentials_from_a_url,
{
	const ProxySettings p = ProxySettings::fromString("http://user:p%40ss%3Aword@127.0.0.1:3128");
	return p.getUsername() == "user" && p.getPassword() == "p@ss:word"
		&& !ProxySettings::fromString("http://user:bad%zz@127.0.0.1:3128").isEnabled()
		&& !ProxySettings::fromString("http://us%3Aer:word@127.0.0.1:3128").isEnabled();
});

EXO_TEST(httpproxy_settings_refuse_tls_to_the_proxy,
{
	return !ProxySettings::fromString("https://127.0.0.1:3128").isEnabled();
});

EXO_TEST(httpproxy_settings_refuse_credentials_basic_cannot_carry,
{
	ProxySettings p = ProxySettings::http("127.0.0.1", 3128);
	return !p.setCredentials("us:er", "word") && !p.hasCredentials()
		&& !p.setCredentials("user", std::string(4097, 'a')) && !p.hasCredentials()
		&& p.setCredentials("user", std::string(4096, 'a'));
});

EXO_TEST(httpproxy_settings_tell_the_kinds_apart,
{
	ProxySettings socks("127.0.0.1", 3128);
	socks.setCredentials("user", "word");

	return ProxySettings::http("127.0.0.1", 3128) != ProxySettings("127.0.0.1", 3128)
		&& socks.getBasicAuthorization().empty()
		&& !ProxySettings::http("127.0.0.1", 0).isEnabled()
		&& !ProxySettings::http("", 3128).isEnabled();
});

EXO_TEST(httpproxy_tors_lookups_are_never_sent_to_an_http_proxy,
{
	ProxyDefaultGuard guard;
	ProxySettings proxy = ProxySettings::http("127.0.0.1", 3128);
	proxy.setTorExtensions(true);
	ProxySettings::setDefault(proxy);

	return !Samurai::IO::Net::DNS::SocksResolver::forward(*loop, nullptr, "example.com");
});

/* ------------------------------------------------------------------------- */
/* A stub HTTP proxy on the loopback                                          */
/* ------------------------------------------------------------------------- */

/*
 * Reads a request head, answers it with the next of 'replies' (the last again
 * once they run out), and after a 2xx to CONNECT stands in for the peer. It
 * parses by hand, so that it does not share a mistake with what it tests.
 */
class StubProxy
	: public Samurai::IO::Net::ServerSocketEventHandler
	, public Samurai::IO::Net::SocketEventHandler
{
	public:
		std::vector<std::string> replies{OK_REPLY};
		/* Sent in the same write as the reply, as the peer's first bytes. */
		std::string greeting;
		bool hangup = false;
		bool stall = false;
		/* Become an https server once the tunnel is up, answering PAGE. */
		bool serve_tls = false;

		std::vector<std::string> requests;
		bool tunnelled = false;
		std::string payload;

		StubProxy()
		{
			InetSocketAddress any((uint16_t) 0);
			server = Samurai::IO::Net::ServerSocket::create(*loop, this, any);
			if (!server || server->getFD() == INVALID_SOCKET || !server->listen()) return;
			port = server->getLocalPort();
		}

		~StubProxy() override { accepted.reset(); server.reset(); }

		StubProxy(const StubProxy&) = delete;
		StubProxy& operator=(const StubProxy&) = delete;

		bool ready() const { return port != 0; }
		ProxySettings settings() const { return ProxySettings::http("127.0.0.1", port); }

		std::string request(size_t n = 0) const { return n < requests.size() ? requests[n] : std::string(); }

		bool say(const std::string& text)
		{
			return accepted && tunnelled && accepted->write(text.data(), text.size()) == (ssize_t) text.size();
		}

	protected:
		void EventAcceptError(const Samurai::IO::Net::ServerSocket*, const char*) override { }

		void EventAcceptSocket(const Samurai::IO::Net::ServerSocket*, std::shared_ptr<Socket> socket) override
		{
			accepted = socket;
			accepted->setEventHandler(this);
			tunnelled = false;
			incoming.clear();
		}

		void EventDataAvailable(const Socket* which) override
		{
			Socket* socket = const_cast<Socket*>(which);
			char scratch[4096];
			size_t got = 0;
			std::error_code ec;
			if (socket->read(scratch, sizeof(scratch), got, ec) != Samurai::IO::ReadResult::Ok) return;

			if (tunnelled)
			{
				payload.append(scratch, got);
				if (serve_tls && payload.find("\r\n\r\n") != std::string::npos)
					socket->write(PAGE.data(), PAGE.size());
				return;
			}

			incoming.append(scratch, got);
			const size_t end = incoming.find("\r\n\r\n");
			if (end == std::string::npos) return;

			requests.push_back(incoming.substr(0, end + 4));
			if (stall) return;
			if (hangup) { accepted.reset(); return; }

			const std::string reply = replies[std::min(requests.size(), replies.size()) - 1];
			const bool connect = incoming.compare(0, 8, "CONNECT ") == 0;
			incoming.clear();

			const std::string all = reply + greeting;
			socket->write(all.data(), all.size());

			tunnelled = connect && reply.compare(9, 1, "2") == 0;
			if (!tunnelled) { accepted.reset(); return; }

			if (serve_tls)
			{
				const bool untrusted = Samurai::IO::Net::TlsFactory::defaultAllowUntrusted();
				Samurai::IO::Net::TlsFactory::setDefaultAllowUntrusted(true);
				const bool ok = socket->TLSInitialize(true);
				Samurai::IO::Net::TlsFactory::setDefaultAllowUntrusted(untrusted);
				if (ok) socket->TLSsendHandshake();
			}
		}

		void EventDisconnected(const Socket*) override { }
		void EventCanWrite(const Socket*) override { }

	private:
		std::shared_ptr<Samurai::IO::Net::ServerSocket> server;
		std::shared_ptr<Socket> accepted;
		std::string incoming;
		uint16_t port = 0;
};

/* ------------------------------------------------------------------------- */
/* Socket                                                                     */
/* ------------------------------------------------------------------------- */

class ClientRecorder : public Samurai::IO::Net::SocketEventHandler
{
	public:
		bool looked_up = false;
		bool connected = false;
		bool error = false;
		SocketError last_error = SocketError::SocketUnknown;
		std::string received;

	protected:
		void EventHostLookup(const Socket*) override { looked_up = true; }
		void EventConnected(const Socket*) override { connected = true; }
		void EventDisconnected(const Socket*) override { }
		void EventCanWrite(const Socket*) override { }

		void EventDataAvailable(const Socket* which) override
		{
			char scratch[1024];
			size_t got = 0;
			std::error_code ec;
			if (const_cast<Socket*>(which)->read(scratch, sizeof(scratch), got, ec) == Samurai::IO::ReadResult::Ok)
				received.append(scratch, got);
		}

		void EventError(const Socket*, SocketError which, const char*) override
		{
			error = true;
			last_error = which;
		}
};

struct Tunnel
{
	StubProxy stub;
	ClientRecorder events;
	std::shared_ptr<Socket> client;

	~Tunnel()
	{
		if (client) client->setEventHandler(nullptr);
		client.reset();
	}

	/** Connect to 'peer' by way of the stub, and wait for a tunnel or a failure. */
	bool settle(const ProxySettings& proxy, const char* peer = "no-such-host.invalid",
	            std::chrono::milliseconds timeout = std::chrono::milliseconds(5000))
	{
		if (!stub.ready()) return false;
		client = Socket::create(*loop, &events, std::string(peer), 443);
		if (!client) return false;
		client->setProxy(proxy);
		client->setConnectTimeout(timeout);
		client->connect();
		return pump([&] { return events.connected || events.error; });
	}

	bool failed(SocketError which) const
	{
		return events.error && !events.connected && events.last_error == which;
	}
};

EXO_TEST(httpproxy_socket_carries_data_both_ways_without_resolving_the_peer,
{
	Tunnel t;
	EXO_ASSERT(t.settle(t.stub.settings()));
	EXO_ASSERT(t.events.connected && !t.events.looked_up);
	EXO_ASSERT(t.stub.request().compare(0, 41, "CONNECT no-such-host.invalid:443 HTTP/1.1") == 0);

	EXO_ASSERT(t.client->write("ping", 4) == 4);
	EXO_ASSERT(pump([&] { return t.stub.payload == "ping"; }));
	EXO_ASSERT(t.stub.say("pong"));
	EXO_ASSERT(pump([&] { return t.events.received == "pong"; }));
	return true;
});

EXO_TEST(httpproxy_socket_keeps_what_the_peer_sends_with_the_reply,
{
	Tunnel t;
	t.stub.greeting = "\r\n\r\npeer speaks first";
	EXO_ASSERT(t.settle(t.stub.settings()));
	EXO_ASSERT(t.events.connected);
	EXO_ASSERT(pump([&] { return t.events.received.size() >= t.stub.greeting.size(); }));
	return t.events.received == t.stub.greeting;
});

EXO_TEST(httpproxy_socket_sends_credentials_and_reports_their_refusal,
{
	Tunnel t;
	t.stub.replies = {"HTTP/1.1 407 Proxy Authentication Required\r\nContent-Length: 0\r\n\r\n"};
	ProxySettings proxy = t.stub.settings();
	proxy.setCredentials("Aladdin", "open sesame");

	EXO_ASSERT(t.settle(proxy));
	EXO_ASSERT(t.stub.request().find("Basic QWxhZGRpbjpvcGVuIHNlc2FtZQ==") != std::string::npos);
	return t.failed(SocketError::ProxyAuthFailed);
});

EXO_TEST(httpproxy_socket_reports_a_proxy_that_hangs_up,
{
	Tunnel t;
	t.stub.hangup = true;
	return t.settle(t.stub.settings()) && t.failed(SocketError::ProxyProtocol);
});

EXO_TEST(httpproxy_socket_times_out_on_a_proxy_that_says_nothing,
{
	Tunnel t;
	t.stub.stall = true;
	return t.settle(t.stub.settings(), "no-such-host.invalid", std::chrono::milliseconds(200))
		&& t.failed(SocketError::ConnectionTimeout);
});

EXO_TEST(httpproxy_socket_never_contacts_the_proxy_about_a_private_peer,
{
	Tunnel t;
	EXO_ASSERT(t.settle(t.stub.settings(), "192.168.1.1"));
	pump([] { return false; }, 50);
	return t.failed(SocketError::ProxyRefused) && t.stub.requests.empty();
});

/* ------------------------------------------------------------------------- */
/* HTTP::Client                                                               */
/* ------------------------------------------------------------------------- */

class Fetch : public Samurai::IO::Net::HTTP::RequestEventHandler
{
	public:
		bool done = false;
		HttpStatus status = HttpStatus::Ok;
		int code = 0;
		std::string body;

		bool get(const char* url, const Client::Options& options)
		{
			Client client(*loop, this, options);
			client.get(URL(url));
			return pump([&] { return done; });
		}

	protected:
		void EventHttpResponse(Client*, const Samurai::IO::Net::HTTP::Response& response) override
		{
			code = response.getStatusCode();
			body = response.getBody();
			done = true;
		}

		void EventHttpError(Client*, HttpStatus why, const char*) override
		{
			status = why;
			done = true;
		}
};

Client::Options through(const ProxySettings& proxy)
{
	Client::Options options;
	options.proxy = proxy;
	options.timeout = std::chrono::milliseconds(4000);
	options.allowUntrustedCertificate = true;
	options.maxRedirects = 3;
	return options;
}

EXO_TEST(httpproxy_client_has_the_proxy_fetch_a_plain_url,
{
	StubProxy stub;
	EXO_ASSERT(stub.ready());
	stub.replies = {PAGE};
	ProxySettings proxy = stub.settings();
	proxy.setCredentials("a", "b");

	Fetch fetch;
	EXO_ASSERT(fetch.get("http://no-such-host.invalid:8080/a/b?c=d", through(proxy)));
	EXO_ASSERT(fetch.code == 200 && fetch.body == "hello");

	const std::string request = stub.request();
	return request.find("GET http://no-such-host.invalid:8080/a/b?c=d HTTP/1.1\r\n") == 0
		&& request.find("\r\nHost: no-such-host.invalid:8080\r\n") != std::string::npos
		&& request.find("\r\nProxy-Authorization: Basic YTpi\r\n") != std::string::npos;
});

EXO_TEST(httpproxy_client_takes_the_process_default_and_can_decline_it,
{
	ProxyDefaultGuard guard;
	StubProxy stub;
	EXO_ASSERT(stub.ready());
	stub.replies = {PAGE};
	ProxySettings::setDefault(stub.settings());

	Client::Options options = through(ProxySettings());
	options.proxy.reset();
	Fetch fetch;
	EXO_ASSERT(fetch.get("http://no-such-host.invalid/", options));
	EXO_ASSERT(fetch.code == 200 && stub.requests.size() == 1);

	/* Straight to the stub's own port, so it arrives as any server's would. */
	Fetch direct;
	const std::string url = "http://" + stub.settings().toString() + "/direct";
	EXO_ASSERT(direct.get(url.c_str(), through(ProxySettings())));
	return direct.code == 200 && stub.request(1).compare(0, 12, "GET /direct ") == 0;
});

EXO_TEST(httpproxy_client_tunnels_https_and_keeps_the_password_from_the_server,
{
	EXO_ASSERT(tls_test_keys_claimed().ready);
	StubProxy stub;
	EXO_ASSERT(stub.ready());
	stub.serve_tls = true;
	ProxySettings proxy = stub.settings();
	proxy.setCredentials("a", "b");

	Fetch fetch;
	EXO_ASSERT(fetch.get("https://no-such-host.invalid/secret", through(proxy)));
	EXO_ASSERT(fetch.code == 200 && fetch.body == "hello");

	/* The proxy saw where to and who is asking; the server, the rest. */
	return stub.request().compare(0, 41, "CONNECT no-such-host.invalid:443 HTTP/1.1") == 0
		&& stub.request().find("Proxy-Authorization: Basic YTpi") != std::string::npos
		&& stub.request().find("secret") == std::string::npos
		&& stub.payload.compare(0, 12, "GET /secret ") == 0
		&& stub.payload.find("Proxy-Authorization") == std::string::npos;
});

EXO_TEST(httpproxy_client_still_verifies_the_certificate_in_a_tunnel,
{
	EXO_ASSERT(tls_test_keys_claimed().ready);
	StubProxy stub;
	EXO_ASSERT(stub.ready());
	stub.serve_tls = true;

	Client::Options options = through(stub.settings());
	options.allowUntrustedCertificate = false;
	Fetch fetch;
	EXO_ASSERT(fetch.get("https://no-such-host.invalid/", options));
	return fetch.status == HttpStatus::TlsFailed && stub.payload.empty();
});

EXO_TEST(httpproxy_client_follows_a_redirect_from_fetched_to_tunnelled,
{
	EXO_ASSERT(tls_test_keys_claimed().ready);
	StubProxy stub;
	EXO_ASSERT(stub.ready());
	stub.serve_tls = true;
	stub.replies = {"HTTP/1.1 301 Moved\r\nLocation: https://no-such-host.invalid/new\r\nContent-Length: 0\r\n\r\n", OK_REPLY};

	Fetch fetch;
	EXO_ASSERT(fetch.get("http://no-such-host.invalid/old", through(stub.settings())));
	return fetch.code == 200 && stub.requests.size() == 2
		&& stub.request(0).compare(0, 4, "GET ") == 0
		&& stub.request(1).compare(0, 8, "CONNECT ") == 0
		&& stub.payload.compare(0, 9, "GET /new ") == 0;
});

EXO_TEST(httpproxy_client_reports_refused_credentials_the_same_either_way,
{
	for (const char* url : {"http://no-such-host.invalid/", "https://no-such-host.invalid/"})
	{
		StubProxy stub;
		EXO_ASSERT(stub.ready());
		stub.replies = {"HTTP/1.1 407 No\r\nContent-Length: 0\r\n\r\n"};
		Fetch fetch;
		EXO_ASSERT(fetch.get(url, through(stub.settings())));
		EXO_ASSERT(fetch.status == HttpStatus::ConnectFailed && stub.requests.size() == 1);
	}
	return true;
});

EXO_TEST(httpproxy_client_never_asks_the_proxy_for_a_private_url,
{
	for (const char* url : {"http://192.168.1.1/", "http://localhost/", "http://[::1]/", "https://10.0.0.1/"})
	{
		StubProxy stub;
		EXO_ASSERT(stub.ready());
		Fetch fetch;
		EXO_ASSERT(fetch.get(url, through(stub.settings())));
		EXO_ASSERT(fetch.status == HttpStatus::ConnectFailed && stub.requests.empty());
	}
	return true;
});

}

// eof
