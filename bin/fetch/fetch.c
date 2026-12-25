/*
 * fetch: get a file over HTTP or HTTPS.
 *   fetch [-q] [-o file] http[s]://host[:port]/path
 * The host may be an IPv6 address in brackets: http://[fec0::2]:8080/.
 * Writes it to standard output, or the file.  Follows redirections.
 *
 * HTTPS is LibreSSL's libtls: the server's certificate must be signed
 * by one of /etc/ssl/cert.pem's (or $SSL_CA_CERT_FILE's) and be for the
 * host, and it must be valid now, by the system's clock.
 */
#include <err.h>
#include <fcntl.h>
#include <netdb.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <tls.h>
#include <unistd.h>
#include <sys/socket.h>
#include <inix/sys.h>

#define MAX_REDIRECTS 5

static bool quiet;

struct url {
	char host[256], port[8], path[1024];
	bool bracketed;                 /* an IPv6 address, written [...] */
	bool tls;                       /* https */
};

/* A connection to the server: a socket, and over it TLS for https. */
struct conn {
	int fd;
	struct tls *tls;
};

static bool parse_url(const char *s, struct url *u)
{
	if (strncmp(s, "http://", 7) == 0) {
		u->tls = false;
		s += 7;
	} else if (strncmp(s, "https://", 8) == 0) {
		u->tls = true;
		s += 8;
	} else {
		warnx("%s: only http:// and https:// are supported", s);
		return false;
	}
	u->bracketed = *s == '[';
	size_t hl = u->bracketed ? strcspn(++s, "]") : strcspn(s, ":/");
	if (hl == 0 || hl >= sizeof(u->host) || (u->bracketed && s[hl] != ']'))
		return false;
	memcpy(u->host, s, hl);
	u->host[hl] = '\0';
	s += hl + u->bracketed;
	strcpy(u->port, u->tls ? "443" : "80");
	if (*s == ':') {
		size_t pl = strcspn(++s, "/");
		if (pl == 0 || pl >= sizeof(u->port))
			return false;
		memcpy(u->port, s, pl);
		u->port[pl] = '\0';
		s += pl;
	}
	snprintf(u->path, sizeof(u->path), "%s", *s ? s : "/");
	return true;
}

static int dial(const struct url *u)
{
	struct addrinfo hints = { .ai_family = AF_UNSPEC, .ai_socktype = SOCK_STREAM }, *res;
	int gai = getaddrinfo(u->host, u->port, &hints, &res);
	if (gai) {
		warnx("%s: %s", u->host, gai_strerror(gai));
		return -1;
	}
	/* Each address in turn, until one answers. */
	int s = -1;
	for (struct addrinfo *ai = res; ai && s < 0; ai = ai->ai_next) {
		s = socket(ai->ai_family, SOCK_STREAM, 0);
		if (s >= 0 && connect(s, ai->ai_addr, ai->ai_addrlen) < 0) {
			close(s);
			s = -1;
		}
	}
	if (s < 0)
		warn("%s port %s", u->host, u->port);
	freeaddrinfo(res);
	return s;
}

/* The TLS configuration, made at the first https: the default (TLS 1.2
 * and 1.3, the certificate checked), with $SSL_CA_CERT_FILE's roots if
 * set. */
static struct tls_config *tls_conf(void)
{
	static struct tls_config *conf;
	const char *ca = getenv("SSL_CA_CERT_FILE");

	if (conf)
		return conf;
	if (tls_init() < 0 || (conf = tls_config_new()) == NULL)
		errx(1, "cannot set up TLS");
	if (ca && *ca && tls_config_set_ca_file(conf, ca) < 0)
		errx(1, "%s: %s", ca, tls_config_error(conf));
	return conf;
}

static void conn_close(struct conn *c)
{
	if (c->tls) {
		/* (A server's EOF without close_notify is no matter here:
		 * the body's length was checked, if it was given.) */
		int r;
		do
			r = tls_close(c->tls);
		while (r == TLS_WANT_POLLIN || r == TLS_WANT_POLLOUT);
		tls_free(c->tls);
	}
	close(c->fd);
}

/* Connect to u's server, with TLS for https.  False, said why, if not. */
static bool conn_open(struct conn *c, const struct url *u)
{
	c->tls = NULL;
	if ((c->fd = dial(u)) < 0)
		return false;
	if (!u->tls)
		return true;
	if ((c->tls = tls_client()) == NULL)
		errx(1, "cannot set up TLS");
	/* The host names the server for SNI, and is what its certificate
	 * must be for. */
	if (tls_configure(c->tls, tls_conf()) < 0 ||
	    tls_connect_socket(c->tls, c->fd, u->host) < 0 ||
	    tls_handshake(c->tls) < 0) {
		warnx("%s: %s", u->host, tls_error(c->tls));
		conn_close(c);
		return false;
	}
	return true;
}

/* Read what has come, up to len: the count, 0 at the end, -1 (said why)
 * on an error. */
static ssize_t conn_read(struct conn *c, void *buf, size_t len)
{
	if (!c->tls) {
		ssize_t r = read(c->fd, buf, len);
		if (r < 0)
			warn("read");
		return r;
	}
	for (;;) {
		ssize_t r = tls_read(c->tls, buf, len);
		if (r == TLS_WANT_POLLIN || r == TLS_WANT_POLLOUT)
			continue;
		if (r < 0)
			warnx("%s", tls_error(c->tls));
		return r;
	}
}

/* Write all of buf: false (said why) if not. */
static bool conn_write(struct conn *c, const void *buf, size_t len)
{
	while (len > 0) {
		ssize_t w = c->tls ? tls_write(c->tls, buf, len) : write(c->fd, buf, len);
		if (c->tls && (w == TLS_WANT_POLLIN || w == TLS_WANT_POLLOUT))
			continue;
		if (w < 0) {
			if (c->tls)
				warnx("%s", tls_error(c->tls));
			else
				warn("write");
			return false;
		}
		buf = (const char *)buf + w;
		len -= w;
	}
	return true;
}

/*
 * One request.  Returns the status code, and the redirection's target
 * in location; the body (of a 2xx answer) goes to out.
 */
static int get(const struct url *u, int out, char *location, size_t loclen, uint64_t *bytes)
{
	struct conn c;
	char req[1500];
	if (!conn_open(&c, u))
		return -1;
	int n = snprintf(req, sizeof(req),
			 "GET %s HTTP/1.0\r\nHost: %s%s%s\r\nUser-Agent: fetch (Inix)\r\n"
			 "Accept: */*\r\nConnection: close\r\n\r\n", u->path,
			 u->bracketed ? "[" : "", u->host, u->bracketed ? "]" : "");
	if (!conn_write(&c, req, n)) {
		conn_close(&c);
		return -1;
	}

	/* The head: the status line and the header fields, up to an empty line. */
	static char buf[65536];
	size_t have = 0;
	char *end = NULL;
	while (!end) {
		ssize_t r = conn_read(&c, buf + have, sizeof(buf) - 1 - have);
		if (r <= 0) {
			if (r == 0)
				warnx("%s: no answer", u->host);
			conn_close(&c);
			return -1;
		}
		have += r;
		buf[have] = '\0';
		end = strstr(buf, "\r\n\r\n");
		if (!end && have == sizeof(buf) - 1) {
			warnx("the answer's head is too long");
			conn_close(&c);
			return -1;
		}
	}
	int status = 0;
	if (sscanf(buf, "HTTP/%*d.%*d %d", &status) != 1) {
		warnx("not an HTTP answer");
		conn_close(&c);
		return -1;
	}
	/* Where it redirects to, and how long the body is, if it says. */
	location[0] = '\0';
	bool sized = false;
	uint64_t size = 0;
	for (char *line = strstr(buf, "\r\n") + 2; line < end; line = strstr(line, "\r\n") + 2) {
		if (strncasecmp(line, "Location:", 9) == 0) {
			char *v = line + 9;
			while (*v == ' ')
				v++;
			size_t l = strcspn(v, "\r");
			snprintf(location, loclen, "%.*s", (int)(l < loclen ? l : loclen - 1), v);
		} else if (strncasecmp(line, "Content-Length:", 15) == 0) {
			sized = true;
			size = strtoull(line + 15, NULL, 10);
		}
	}
	if (status < 200 || status > 299) {
		conn_close(&c);
		return status;
	}

	/*
	 * The body: what came after the head, then the rest, to its length
	 * if given, else to the end.  (A body cut short must not pass for
	 * the file: over TLS an attacker can end the connection.)
	 */
	char *body = end + 4;
	size_t blen = have - (body - buf);
	*bytes = 0;
	for (;;) {
		if (sized && *bytes + blen > size)
			blen = size - *bytes;
		if (blen && write(out, body, blen) != (ssize_t)blen) {
			warn("write");
			conn_close(&c);
			return -1;
		}
		*bytes += blen;
		if (sized && *bytes == size)
			break;
		ssize_t r = conn_read(&c, buf, sizeof(buf));
		if (r < 0) {
			conn_close(&c);
			return -1;
		}
		if (r == 0)
			break;
		body = buf;
		blen = r;
	}
	conn_close(&c);
	if (sized && *bytes < size) {
		warnx("%s: the answer ended after %llu of its %llu bytes", u->host,
		      (unsigned long long)*bytes, (unsigned long long)size);
		return -1;
	}
	return status;
}

static int usage(void)
{
	fprintf(stderr, "usage: fetch [-q] [-o file] http[s]://host[:port]/path\n");
	return 2;
}

int main(int argc, char **argv)
{
	const char *output = NULL;
	int c;

	while ((c = getopt(argc, argv, "qo:")) != -1) {
		switch (c) {
		case 'q': quiet = true; break;
		case 'o': output = optarg; break;
		default: return usage();
		}
	}
	if (optind != argc - 1)
		return usage();

	struct url u;
	if (!parse_url(argv[optind], &u))
		return 1;
	int out = 1;
	if (output && (out = open(output, O_WRONLY | O_CREAT | O_TRUNC, 0644)) < 0)
		err(1, "%s", output);

	uint64_t start = sys_clock(), bytes = 0;
	for (int redirects = 0;; redirects++) {
		char location[1024];
		int status = get(&u, out, location, sizeof(location), &bytes);
		if (status < 0)
			return 1;
		if (status >= 300 && status <= 399 && location[0] && redirects < MAX_REDIRECTS) {
			/* (On the same server, with the same scheme.) */
			if (location[0] == '/')
				snprintf(u.path, sizeof(u.path), "%s", location);
			else if (!parse_url(location, &u))
				return 1;
			if (!quiet)
				warnx("redirected to %s", location);
			continue;
		}
		if (status < 200 || status > 299)
			errx(1, "%s: HTTP status %d", u.host, status);
		break;
	}
	if (output) {
		close(out);
		if (!quiet) {
			uint64_t ms = (sys_clock() - start) / 1000000 + 1;
			fprintf(stderr, "%s: %lu bytes in %lu.%03lu s (%lu KiB/s)\n", output,
				(unsigned long)bytes, (unsigned long)(ms / 1000),
				(unsigned long)(ms % 1000), (unsigned long)(bytes * 1000 / 1024 / ms));
		}
	}
	return 0;
}
