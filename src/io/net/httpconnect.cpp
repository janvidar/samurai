/*
 * Copyright (C) 2026 Jan Vidar Krey, janvidar@extatic.org
 * See the file "COPYING" for licensing details.
 */

#include <samurai/samurai.h>
#include <samurai/io/net/httpconnect.h>
#include <samurai/io/net/inetaddress.h>

#include <algorithm>
#include <string_view>

namespace {

/* The longest name DNS has, as SOCKS5 limits it to. */
constexpr size_t MAX_NAME = 255;

/* What every reply begins with, whatever the minor version. */
constexpr std::string_view REPLY_PREFIX = "HTTP/1.";

/* "HTTP/1.x nnn", which is the least a status line holds: a whole reply is at
   least the two line ends longer, so reading this much first is safe. */
constexpr size_t STATUS_LENGTH = 12;

bool is_digit(char c) { return c >= '0' && c <= '9'; }

/*
 * A name that can go on the request line. An allow list: anything else there - a
 * space, a line end, an '@' or a '/' - would be read as something other than
 * part of the name.
 */
bool is_plain_name(const std::string& name)
{
	return !name.empty() && name.size() <= MAX_NAME
		&& std::all_of(name.begin(), name.end(), [](char c) {
			return is_digit(c) || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
				|| c == '-' || c == '.' || c == '_';
		});
}

/*
 * A refusal in a socket handler's terms. What a gateway says about the peer is
 * reported as though we had gone to the peer ourselves, as SOCKS5's replies are;
 * anything else is the proxy declining.
 */
Samurai::IO::Net::SocketError classify_status(unsigned code, const char*& message)
{
	using Samurai::IO::Net::SocketError;

	switch (code)
	{
		case 403:
			message = "Proxy policy does not allow this connection";
			return SocketError::ProxyRefused;
		case 502:
		case 503:
			message = "Host is unreachable from the proxy";
			return SocketError::HostUnreachable;
		case 504:
			message = "Proxy timed out reaching the host";
			return SocketError::ConnectionTimeout;
	}

	message = "Proxy refused the request";
	return SocketError::ProxyRefused;
}

}


Samurai::IO::Net::HttpConnectHandshake::HttpConnectHandshake(
	const Samurai::IO::Net::ProxySettings& proxy, const std::string& target, uint16_t port)
	: has_credentials(proxy.hasCredentials())
{
	const InetAddress address(target);
	const InetAddress::Version version = address.getType();

	std::string authority;
	if (version == InetAddress::Version::IPv6) authority = "[" + address.getAddress() + "]";
	else if (version == InetAddress::Version::IPv4) authority = address.getAddress();
	else if (is_plain_name(target)) authority = target;

	if (authority.empty() || !port)
	{
		fail(SocketError::ProxyProtocol, "The peer cannot be named to an HTTP proxy");
		return;
	}

	if (!proxy.allowsTarget(target))
	{
		fail(SocketError::ProxyRefused,
		     "Refusing to ask a proxy for a peer on the local network");
		return;
	}

	authority += ":" + std::to_string(port);

	std::string request = "CONNECT " + authority + " HTTP/1.1\r\n"
		"Host: " + authority + "\r\n";
	if (has_credentials)
		request += "Proxy-Authorization: " + proxy.getBasicAuthorization() + "\r\n";

	queue(request + "\r\n");
}


void Samurai::IO::Net::HttpConnectHandshake::consumeOutgoing(size_t length)
{
	if (status != Status::NeedWrite) return;

	out_sent += std::min(length, out.size() - out_sent);
	if (out_sent == out.size()) status = Status::NeedRead;
}


/*
 * The head ends at an empty line, and a line may end in a bare LF, so the least
 * that can still be to come is one byte when only the LF of that empty line is
 * missing, and two ("\n\n") in the middle of a line.
 */
size_t Samurai::IO::Net::HttpConnectHandshake::wanted() const
{
	if (status != Status::NeedRead) return 0;
	if (!have_status && line.size() < STATUS_LENGTH) return STATUS_LENGTH - line.size();
	if (line.empty() || line == "\r") return 1;
	return 2;
}


Samurai::IO::Net::ProxyHandshake::Status
Samurai::IO::Net::HttpConnectHandshake::feed(const char* data, size_t length, size_t& consumed)
{
	consumed = 0;

	while (status == Status::NeedRead && consumed < length)
	{
		const char c = data[consumed++];

		if (++received > MAX_REPLY)
		{
			fail(SocketError::ProxyProtocol, "Proxy reply is too long");
			break;
		}

		if (c == '\n')
		{
			endOfLine();
			continue;
		}

		line += c;

		/* Said as soon as it is known: what is not HTTP may never end a line. */
		if (!have_status && line.size() <= REPLY_PREFIX.size()
		 && line != REPLY_PREFIX.substr(0, line.size()))
			fail(SocketError::ProxyProtocol, "Proxy is not an HTTP proxy");
	}

	return status;
}


void Samurai::IO::Net::HttpConnectHandshake::endOfLine()
{
	if (!line.empty() && line.back() == '\r') line.pop_back();

	if (have_status)
	{
		/* The fields say nothing that changes what happens next. */
		if (line.empty()) endOfHead();
		line.clear();
		return;
	}

	/* HTTP/1.x nnn, and then nothing or a space and the reason. */
	const std::string_view text(line);
	if (text.size() < STATUS_LENGTH
	 || text.substr(0, REPLY_PREFIX.size()) != REPLY_PREFIX
	 || !is_digit(text[7]) || text[8] != ' '
	 || !is_digit(text[9]) || !is_digit(text[10]) || !is_digit(text[11])
	 || (text.size() > STATUS_LENGTH && text[12] != ' '))
	{
		fail(SocketError::ProxyProtocol, "Proxy is not an HTTP proxy");
		return;
	}

	code = (unsigned) ((text[9] - '0') * 100 + (text[10] - '0') * 10 + (text[11] - '0'));
	have_status = true;
	line.clear();
}


void Samurai::IO::Net::HttpConnectHandshake::endOfHead()
{
	if (code >= 200 && code <= 299)
	{
		status = Status::Done;
		return;
	}

	/* An interim reply, with the real one to follow. Not 101: that one is final,
	   and switches to a protocol nobody asked for. */
	if (code >= 100 && code <= 199 && code != 101)
	{
		have_status = false;
		return;
	}

	if (code == 407)
	{
		fail(SocketError::ProxyAuthFailed, has_credentials
			? "Proxy rejected the credentials" : "Proxy requires a username and password");
		return;
	}

	if (code < 300 || code > 599)
	{
		fail(SocketError::ProxyProtocol, "Proxy answered with a status that is not a reply");
		return;
	}

	const char* message = "";
	const SocketError error = classify_status(code, message);
	fail(error, message);
}

// eof
