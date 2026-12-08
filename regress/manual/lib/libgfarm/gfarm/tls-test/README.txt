Requirements:

- Gfarm installed (make install at the top directory).  The tests run
  .libs/tls-test, which uses the installed libgfarm.
- netstat command (net-tools package)
- pkill command (procps package)
- timeout command (coreutils package)
- sudo

How to test:

% make
% sudo make env
% make run-test
% make run-test-interactive
	... requires user interaction and must login with a tty/pty
		 for passphrase input.

Running with valgrind:

Use following environmental variables:
	__RUN_VALGRIND__
	An enviromnment variable to determine run valgrind or not

If ./suppressed_funcs exists valgrind uses it as the supression file.

Verification of the own certificate:

libgfarm verifies the own certificate of a server, and of a client with
mutual authentication, when it creates the TLS context.  tls-test does
it only with the --verify_self_certificate option, since many of the
tests use a certificate which cannot be verified with the CA path of
the side itself, to test the verification of the peer.  test14.sh tests
this verification.
