/* One error per problem: an error inside a compound literal (in a call, subscripted) does not end the function body. */
void use(const char *const *a);
void f(void)
{
	use((const char *[]){ "world", NULL });
	use((const char *[]){ "a", "b" });
}
int g(void) { return 1; }
void f2(void)
{
	use(nope);
	use((int[]){ 1, nope }[0]);
	int a[2] = { 1, nope };
}
