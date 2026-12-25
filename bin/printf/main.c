/* printf: the program (printf.c is shared with the shell's builtin). */
int printf_main(int argc, char **argv);

int main(int argc, char **argv)
{
	return printf_main(argc, argv);
}
