/*
 * fetch: get a file over HTTP.
 *   fetch [-q] [-o file] http://host[:port]/path
 * Writes it to standard output, or the file.  Follows redirections.
 */
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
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
};

static bool parse_url(const char *s, struct url *u)
{
	if (strncmp(s, "http://", 7) != 0) {
		fprintf(stderr, "fetch: %s: only http:// is supported\n", s);
		return false;
	}
	s += 7;
	size_t hl = strcspn(s, ":/");
	if (hl == 0 || hl >= sizeof(u->host))
		return false;
	memcpy(u->host, s, hl);
	u->host[hl] = '\0';
	s += hl;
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
	struct addrinfo hints = { .ai_family = AF_INET, .ai_socktype = SOCK_STREAM }, *res;
	int err = getaddrinfo(u->host, u->port, &hints, &res);
	if (err) {
		fprintf(stderr, "fetch: %s: %s\n", u->host, gai_strerror(err));
		return -1;
	}
	int s = socket(AF_INET, SOCK_STREAM, 0);
	if (s < 0 || connect(s, res->ai_addr, res->ai_addrlen) < 0) {
		fprintf(stderr, "fetch: %s port %s: %s\n", u->host, u->port, strerror(errno));
		freeaddrinfo(res);
		return -1;
	}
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
			 "GET %s HTTP/1.0\r\nHost: %s\r\nUser-Agent: fetch (Inix)\r\n"
			 "Accept: */*\r\nConnection: close\r\n\r\n", u->path, u->host);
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
			fprintf(stderr, "fetch: %s: no answer\n", u->host);
			close(s);
			return -1;
		}
		have += r;
		buf[have] = '\0';
		end = strstr(buf, "\r\n\r\n");
		if (!end && have == sizeof(buf) - 1) {
			fprintf(stderr, "fetch: the answer's head is too long\n");
			close(s);
			return -1;
		}
	}
	int status = 0;
	if (sscanf(buf, "HTTP/%*d.%*d %d", &status) != 1) {
		fprintf(stderr, "fetch: not an HTTP answer\n");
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
	if (output && (out = open(output, O_WRONLY | O_CREAT | O_TRUNC, 0644)) < 0) {
		fprintf(stderr, "fetch: %s: %s\n", output, strerror(errno));
		return 1;
	}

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
				fprintf(stderr, "fetch: redirected to %s\n", location);
			continue;
		}
		if (status < 200 || status > 299) {
			fprintf(stderr, "fetch: %s: HTTP status %d\n", u.host, status);
			return 1;
		}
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
