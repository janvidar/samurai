# Security

Please report a security problem privately, so that it can be fixed before it is widely known: open the repository's **Security** tab on GitHub and choose **Report a vulnerability**, or go straight to
https://github.com/janvidar/samurai/security/advisories/new

Say which version or commit it is in, what an attacker has to be (a server, a peer, somebody on the network), what they send, and what happens. A capture or a small test helps, but is not needed.

Problems in sockets, TLS, HTTP, XML and the like belong here; those in QuickDC's own protocols to [quickdc](https://github.com/janvidar/quickdc). If in doubt, either is fine.

Fixes go to master, and into the next release and the nightly builds of QuickDC. Older releases are not patched.
