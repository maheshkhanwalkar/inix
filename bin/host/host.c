/* host: look up the addresses of host names. */
#include <netdb.h>
#include <stdio.h>
#include <string.h>
#include <arpa/inet.h>

int main(int argc, char **argv)
{
	int status = 0;

	if (argc < 2) {
		fprintf(stderr, "usage: host name...\n");
		return 2;
	}
	for (int i = 1; i < argc; i++) {
		struct addrinfo hints = { .ai_family = AF_INET, .ai_socktype = SOCK_STREAM,
					  .ai_flags = AI_CANONNAME }, *res;
		int err = getaddrinfo(argv[i], NULL, &hints, &res);
		if (err) {
			fprintf(stderr, "host: %s: %s\n", argv[i], gai_strerror(err));
			status = 1;
			continue;
		}
		const char *canon = res->ai_canonname ? res->ai_canonname : argv[i];
		if (strcasecmp(canon, argv[i]) != 0)
			printf("%s is an alias for %s.\n", argv[i], canon);
		for (struct addrinfo *ai = res; ai; ai = ai->ai_next)
			printf("%s has address %s\n", canon,
			       inet_ntoa(((struct sockaddr_in *)ai->ai_addr)->sin_addr));
		freeaddrinfo(res);
	}
	return status;
}
