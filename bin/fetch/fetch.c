/*
 * fetch: get a file over HTTP.
 *   fetch [-q] [-o file] http://host[:port]/path
 * The host may be an IPv6 address in brackets: http://[fec0::2]:8080/.
 * Writes it to standard output, or the file.  Follows redirections.
 */
#include <err.h>
#include <fcntl.h>
#include <netdb.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <inix/sys.h>

#define MAX_REDIRECTS 5

static bool quiet;

struct url {
	char host[256], port[8], path[1024];
	bool bracketed;                 /* an IPv6 address, written [...] */
};

static bool parse_url(const char *s, struct url *u)
{
	if (strncmp(s, "http://", 7) != 0) {
		warnx("%s: only http:// is supported", s);
		return false;
	}
	s += 7;
	u->bracketed = *s == '[';
	size_t hl = u->bracketed ? strcspn(++s, "]") : strcspn(s, ":/");
	if (hl == 0 || hl >= sizeof(u->host) || (u->bracketed && s[hl] != ']'))
		return false;
	memcpy(u->host, s, hl);
	u->host[hl] = '\0';
	s += hl + u->bracketed;
	strcpy(u->port, "80");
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

/*
 * One request.  Returns the status code, and the redirection's target
 * in location; the body (of a 2xx answer) goes to out.
 */
static int get(const struct url *u, int out, char *location, size_t loclen, uint64_t *bytes)
{
	char req[1500];
	int s = dial(u);
	if (s < 0)
		return -1;
	int n = snprintf(req, sizeof(req),
			 "GET %s HTTP/1.0\r\nHost: %s%s%s\r\nUser-Agent: fetch (Inix)\r\n"
			 "Accept: */*\r\nConnection: close\r\n\r\n", u->path,
			 u->bracketed ? "[" : "", u->host, u->bracketed ? "]" : "");
	if (write(s, req, n) != n) {
		perror("fetch");
		close(s);
		return -1;
	}

	/* The head: the status line and the header fields, up to an empty line. */
	static char buf[65536];
	size_t have = 0;
	char *end = NULL;
	while (!end) {
		ssize_t r = read(s, buf + have, sizeof(buf) - 1 - have);
		if (r <= 0) {
			warnx("%s: no answer", u->host);
			close(s);
			return -1;
		}
		have += r;
		buf[have] = '\0';
		end = strstr(buf, "\r\n\r\n");
		if (!end && have == sizeof(buf) - 1) {
			warnx("the answer's head is too long");
			close(s);
			return -1;
		}
	}
	int status = 0;
	if (sscanf(buf, "HTTP/%*d.%*d %d", &status) != 1) {
		warnx("not an HTTP answer");
		close(s);
		return -1;
	}
	location[0] = '\0';
	for (char *line = strstr(buf, "\r\n") + 2; line < end; line = strstr(line, "\r\n") + 2) {
		if (strncasecmp(line, "Location:", 9) == 0) {
			char *v = line + 9;
			while (*v == ' ')
				v++;
			size_t l = strcspn(v, "\r");
			snprintf(location, loclen, "%.*s", (int)(l < loclen ? l : loclen - 1), v);
		}
	}
	if (status < 200 || status > 299) {
		close(s);
		return status;
	}

	/* The body: what came after the head, then the rest. */
	char *body = end + 4;
	size_t blen = have - (body - buf);
	*bytes = 0;
	for (;;) {
		if (blen && write(out, body, blen) != (ssize_t)blen) {
			perror("fetch");
			close(s);
			return -1;
		}
		*bytes += blen;
		ssize_t r = read(s, buf, sizeof(buf));
		if (r < 0) {
			perror("fetch");
			close(s);
			return -1;
		}
		if (r == 0)
			break;
		body = buf;
		blen = r;
	}
	close(s);
	return status;
}

static int usage(void)
{
	fprintf(stderr, "usage: fetch [-q] [-o file] http://host[:port]/path\n");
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
