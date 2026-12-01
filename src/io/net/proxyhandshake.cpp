/*
 * Copyright (C) 2026 Jan Vidar Krey, janvidar@extatic.org
 * See the file "COPYING" for licensing details.
 */

#include <samurai/samurai.h>
#include <samurai/io/net/httpconnect.h>
#include <samurai/io/net/proxyhandshake.h>
#include <samurai/io/net/socketglue.h>
#include <samurai/io/net/socks5.h>


std::unique_ptr<Samurai::IO::Net::ProxyHandshake>
Samurai::IO::Net::ProxyHandshake::connect(const Samurai::IO::Net::ProxySettings& proxy,
                                          const std::string& target, uint16_t port)
{
	switch (proxy.getKind())
	{
		case ProxySettings::Kind::Socks5:
			return std::make_unique<Socks5Handshake>(
				proxy, Socks5Handshake::Command::Connect, target, port);

		case ProxySettings::Kind::Http:
			return std::make_unique<HttpConnectHandshake>(proxy, target, port);

		case ProxySettings::Kind::None:
			break;
	}
	return nullptr;
}


std::string_view Samurai::IO::Net::ProxyHandshake::outgoing() const
{
	if (out_sent >= out.size()) return std::string_view();
	return std::string_view(out).substr(out_sent);
}


void Samurai::IO::Net::ProxyHandshake::queue(const std::string& bytes)
{
	out = bytes;
	out_sent = 0;
	status = Status::NeedWrite;
}


void Samurai::IO::Net::ProxyHandshake::fail(Samurai::IO::Net::SocketError code, const char* message)
{
	status = Status::Failed;
	error = code;
	error_message = message;
	out.clear();
	out_sent = 0;
}


Samurai::IO::Net::SocketError Samurai::IO::Net::ProxyHandshake::getError(const char*& message) const
{
	message = error_message;
	return error;
}


void Samurai::IO::Net::ProxyHandshake::closed()
{
	if (status == Status::Done || status == Status::Failed) return;
	fail(SocketError::ProxyProtocol, "Proxy closed the connection during the handshake");
}


Samurai::IO::Net::ProxyHandshake::Status
Samurai::IO::Net::proxy_pump(Samurai::IO::Net::ProxyHandshake& handshake, socket_t sd,
                             bool& want_write, std::error_code& ec)
{
	using Status = Samurai::IO::Net::ProxyHandshake::Status;

	want_write = false;
	ec.clear();

	while (true)
	{
		if (handshake.getStatus() == Status::NeedWrite)
		{
			const std::string_view pending = handshake.outgoing();
			const ssize_t sent = ::send(sd, pending.data(), pending.size(),
			                            Samurai::IO::Net::send_flags);

			if (sent < 0)
			{
				const int err = Samurai::IO::Net::net_error();
				if (err == EAGAIN || err == EWOULDBLOCK || err == EINTR)
				{
					want_write = true;
					return handshake.getStatus();
				}
				ec = Samurai::system_error(err);
				return handshake.getStatus();
			}

			handshake.consumeOutgoing((size_t) sent);

			/* A short write leaves the rest for the write notifier. */
			if (handshake.getStatus() == Status::NeedWrite)
			{
				want_write = true;
				return handshake.getStatus();
			}

			continue;
		}

		if (handshake.getStatus() == Status::NeedRead)
		{
			char buf[Samurai::IO::Net::ProxyHandshake::MAX_STEP];
			const size_t want = handshake.wanted();

			/* wanted() is bounded by the grammar, so this cannot be exceeded
			   unless the handshake is in a state it should not be in. */
			if (!want || want > sizeof(buf))
			{
				handshake.closed();
				return handshake.getStatus();
			}

			const ssize_t got = ::recv(sd, buf, want, 0);

			if (got < 0)
			{
				const int err = Samurai::IO::Net::net_error();
				if (err == EAGAIN || err == EWOULDBLOCK || err == EINTR)
					return handshake.getStatus();
				ec = Samurai::system_error(err);
				return handshake.getStatus();
			}

			if (got == 0)
			{
				handshake.closed();
				return handshake.getStatus();
			}

			size_t consumed = 0;
			handshake.feed(buf, (size_t) got, consumed);
			continue;
		}

		return handshake.getStatus();
	}
}

// eof
