/*
 * Copyright (C) 2026 Jan Vidar Krey, janvidar@extatic.org
 * See the file "COPYING" for licensing details.
 */

#include <samurai/samurai.h>
#include <samurai/io/net/inetaddress.h>
#include <samurai/io/net/proxy.h>
#include <samurai/io/net/url.h>
#include <samurai/stdc.h>
#include <samurai/util/string.h>

namespace {

/* RFC 1929 puts a single length octet in front of each of the two fields. */
const size_t SOCKS5_MAX_CREDENTIAL = 255;

/* The port IANA registers for SOCKS, which is what a spec naming no port means.
   Tor's SocksPort is 9050 instead, which is why ProxySettings::tor() exists
   rather than leaving a caller to remember it. */
const uint16_t SOCKS5_DEFAULT_PORT = 1080;

/* Basic has no limit of its own. This one keeps a request within what proxies
   take for a whole header block, with room for a token used as a password. */
const size_t HTTP_MAX_CREDENTIAL = 4096;

/* What http:// means when it names no port. */
const uint16_t HTTP_DEFAULT_PORT = 80;

std::string base64(const std::string& text)
{
	static const char digits[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	std::string out;
	out.reserve((text.size() + 2) / 3 * 4);

	for (size_t n = 0; n < text.size(); n += 3)
	{
		const size_t have = text.size() - n;
		uint32_t group = (uint32_t) (uint8_t) text[n] << 16;
		if (have > 1) group |= (uint32_t) (uint8_t) text[n + 1] << 8;
		if (have > 2) group |= (uint32_t) (uint8_t) text[n + 2];

		out += digits[group >> 18 & 0x3f];
		out += digits[group >> 12 & 0x3f];
		out += have > 1 ? digits[group >> 6 & 0x3f] : '=';
		out += have > 2 ? digits[group & 0x3f] : '=';
	}
	return out;
}


/**
 * Whether an address is one the proxy has no business being asked for.
 *
 * Tor routes none of these - no exit relay carries RFC 1918, loopback or
 * link-local - so asking can only fail. On a proxy that is not Tor it can
 * succeed, which is worse: a peer the program did not pick for itself would
 * turn the proxy into a way to reach machines on its network.
 *
 * isValid() is part of the test rather than a separate one: it already rejects
 * 0.0.0.0, the unspecified address and 240.0.0.0/4, none of which name a peer.
 */
bool is_local_address(const Samurai::IO::Net::InetAddress& address)
{
	return !address.isValid()
		|| address.isLoopback()
		|| address.isPrivate()
		|| address.isLinkLocal()
		|| address.isMulticast();
}


/**
 * The names that mean "this machine" or "this network" without being literals.
 *
 * A proxy resolves a name on the far side, so what one resolves to is not
 * knowable here and is deliberately not checked. These three are the exception:
 * they cannot mean anything else, and each is a plausible slip rather than a
 * contrived one.
 */
bool is_local_name(const std::string& name)
{
	if (Samurai::Util::iequals(name, "localhost")) return true;

	const std::string::size_type dot = name.rfind('.');
	if (dot == std::string::npos) return false;

	const std::string suffix = name.substr(dot);
	return Samurai::Util::iequals(suffix, ".local")
		|| Samurai::Util::iequals(suffix, ".localhost");
}

/*
 * The process default. A function-local static rather than a namespace-scope
 * one so that it is constructed on first use: a Socket built from a constructor
 * of another static object would otherwise read it before it existed.
 */
Samurai::IO::Net::ProxySettings& defaultProxy()
{
	static Samurai::IO::Net::ProxySettings settings;
	return settings;
}

}


Samurai::IO::Net::ProxySettings::ProxySettings(const std::string& host_, uint16_t port_)
	: ProxySettings(Kind::Socks5, host_, port_)
{
}


Samurai::IO::Net::ProxySettings::ProxySettings(Kind kind_, const std::string& host_, uint16_t port_)
	: kind(host_.empty() || port_ == 0 ? Kind::None : kind_)
	, host(host_)
	, port(port_)
{
	/* A host with no port, or a port with no host, cannot be connected to.
	   Reporting that as Kind::None means a caller that ignored the difference
	   connects directly rather than to nothing at all. */
	if (kind == Kind::None)
	{
		host.clear();
		port = 0;
	}
}


Samurai::IO::Net::ProxySettings Samurai::IO::Net::ProxySettings::http(const std::string& host, uint16_t port)
{
	return ProxySettings(Kind::Http, host, port);
}


Samurai::IO::Net::ProxySettings Samurai::IO::Net::ProxySettings::tor()
{
	return ProxySettings("127.0.0.1", 9050);
}


Samurai::IO::Net::ProxySettings Samurai::IO::Net::ProxySettings::fromURL(const Samurai::IO::Net::URL& url)
{
	if (!url.isValid()) return ProxySettings();

	const std::string scheme = url.getScheme();

	if (Samurai::Util::iequals(scheme, "http"))
	{
		ProxySettings settings = http(url.getHostname(),
			url.getPort() ? url.getPort() : HTTP_DEFAULT_PORT);

		std::string user;
		std::string pass;
		if (!Samurai::Util::percent_decode(url.getUsername(), user)
		 || !Samurai::Util::percent_decode(url.getPassword(), pass)
		 || !settings.setCredentials(user, pass))
			return ProxySettings();

		return settings;
	}

	/* socks5h:// is the same thing here: a name is never resolved locally, so
	   there is no other spelling to distinguish it from. */
	if (!Samurai::Util::iequals(scheme, "socks5")
	 && !Samurai::Util::iequals(scheme, "socks5h"))
		return ProxySettings();

	const uint16_t port = url.getPort() ? url.getPort() : SOCKS5_DEFAULT_PORT;

	ProxySettings settings(url.getHostname(), port);
	if (!settings.isEnabled()) return settings;

	if (!url.getUsername().empty() || !url.getPassword().empty())
	{
		if (!settings.setCredentials(url.getUsername(), url.getPassword()))
			return ProxySettings();
	}

	return settings;
}


Samurai::IO::Net::ProxySettings Samurai::IO::Net::ProxySettings::fromString(const std::string& spec)
{
	if (spec.empty()) return ProxySettings();

	/* Anything with a scheme goes through the URL parser, which already knows
	   about credentials, bracketed IPv6 literals and zone identifiers. */
	if (spec.find("://") != std::string::npos)
		return fromURL(URL(spec));

	/* A bare "host:port", which is what a command line hands over. Parsed by
	   giving it a scheme rather than by splitting on the last colon here, so
	   that "[::1]:9050" means what it does everywhere else. */
	return fromURL(URL("socks5://" + spec));
}


bool Samurai::IO::Net::ProxySettings::setCredentials(const std::string& user, const std::string& pass)
{
	const size_t limit = kind == Kind::Http ? HTTP_MAX_CREDENTIAL : SOCKS5_MAX_CREDENTIAL;
	if (user.size() > limit) return false;
	if (pass.size() > limit) return false;
	if (kind == Kind::Http && user.find(':') != std::string::npos) return false;

	username = user;
	password = pass;
	return true;
}


std::string Samurai::IO::Net::ProxySettings::getBasicAuthorization() const
{
	if (kind != Kind::Http || !hasCredentials()) return std::string();
	return "Basic " + base64(username + ":" + password);
}


bool Samurai::IO::Net::ProxySettings::allowsTarget(const std::string& target) const
{
	if (allow_private) return true;

	const InetAddress address(target);
	return address.getType() != InetAddress::Version::Unspecified
		? !is_local_address(address) : !is_local_name(target);
}


std::string Samurai::IO::Net::ProxySettings::toString() const
{
	if (kind == Kind::None) return "none";

	/* Bracketed the way a URL would write it, so a literal with colons in it
	   does not read as a host and a port. The credentials are deliberately not
	   included: this ends up in log lines. */
	std::string out;
	if (host.find(':') != std::string::npos)
	{
		out += '[';
		out += host;
		out += ']';
	}
	else
	{
		out += host;
	}

	out += ':';
	out += std::to_string(port);
	return out;
}


bool Samurai::IO::Net::ProxySettings::operator==(const Samurai::IO::Net::ProxySettings& other) const
{
	return kind == other.kind
		&& host == other.host
		&& port == other.port
		&& username == other.username
		&& password == other.password
		&& tor_extensions == other.tor_extensions
		&& allow_private == other.allow_private;
}


const Samurai::IO::Net::ProxySettings& Samurai::IO::Net::ProxySettings::getDefault()
{
	return defaultProxy();
}


void Samurai::IO::Net::ProxySettings::setDefault(const Samurai::IO::Net::ProxySettings& proxy)
{
	defaultProxy() = proxy;
}


void Samurai::IO::Net::ProxySettings::clearDefault()
{
	defaultProxy() = ProxySettings();
}

// eof
