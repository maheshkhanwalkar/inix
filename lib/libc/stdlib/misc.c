#include <stdlib.h>
#include <string.h>

extern char **environ;

char *getenv(const char *name)
{
	size_t n = strlen(name);
	for (char **e = environ; e && *e; e++)
		if (strncmp(*e, name, n) == 0 && (*e)[n] == '=')
			return *e + n + 1;
	return NULL;
}

/* environ starts out pointing into the startup block; copy on first change. */
static int env_owned;

static int env_count(void)
{
	int n = 0;
	while (environ && environ[n])
		n++;
	return n;
}

int unsetenv(const char *name)
{
	size_t n = strlen(name);
	for (char **e = environ; e && *e;) {
		if (strncmp(*e, name, n) == 0 && (*e)[n] == '=') {
			char **p = e;
			do
				p[0] = p[1];
			while (*p++);
		} else {
			e++;
		}
	}
	return 0;
}

int setenv(const char *name, const char *value, int overwrite)
{
	if (getenv(name) && !overwrite)
		return 0;
	unsetenv(name);
	size_t ln = strlen(name), lv = strlen(value);
	char *s = malloc(ln + lv + 2);
	if (!s)
		return -1;
	memcpy(s, name, ln);
	s[ln] = '=';
	memcpy(s + ln + 1, value, lv + 1);

	int n = env_count();
	char **ne = env_owned ? realloc(environ, (n + 2) * sizeof(char *))
			      : malloc((n + 2) * sizeof(char *));
	if (!ne) {
		free(s);
		return -1;
	}
	if (!env_owned)
		memcpy(ne, environ, n * sizeof(char *));
	env_owned = 1;
	ne[n] = s;
	ne[n + 1] = NULL;
	environ = ne;
	return 0;
}

static void swap(char *a, char *b, size_t size)
{
	while (size--) {
		char t = *a;
		*a++ = *b;
		*b++ = t;
	}
}

/* Shell sort: small, not recursive, and good enough for our sizes. */
void qsort(void *base, size_t n, size_t size, int (*cmp)(const void *, const void *))
{
	char *b = base;
	for (size_t gap = n / 2; gap > 0; gap /= 2)
		for (size_t i = gap; i < n; i++)
			for (size_t j = i; j >= gap && cmp(b + (j - gap) * size, b + j * size) > 0; j -= gap)
				swap(b + (j - gap) * size, b + j * size, size);
}

static unsigned long rand_state = 1;

int rand(void)
{
	rand_state = rand_state * 6364136223846793005ul + 1442695040888963407ul;
	return (rand_state >> 33) & RAND_MAX;
}

void srand(unsigned seed)
{
	rand_state = seed;
}
