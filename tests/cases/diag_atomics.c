typedef _Atomic(double) unsupported;
int fail(_Atomic int *p)
{
	return __atomic_load_n(p, __ATOMIC_RELEASE);
}
void wrong_target(void)
{
	__builtin_xcc_read_csr(0);
}
