/* test: the program (test.c is shared with the shell's builtin). */
int test_main(int argc, char **argv);

int main(int argc, char **argv)
{
	return test_main(argc, argv);
}
