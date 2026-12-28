/* A library dyntest opens itself (dlopen), with thread-local data of its own. */
__thread long plug_tls = 100;

long plug_value(long x)
{
	return x * 2 + plug_tls++;
}
