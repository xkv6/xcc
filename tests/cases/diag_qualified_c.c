/* Qualified names are eXtended C; in C, `module` and `import` are plain identifiers. */
int module, import = 2;
int f(void)
{
	return geo::vec::dot(1, 2) + module + import;
}
