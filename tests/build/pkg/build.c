/* Library code built only as far as the program uses it: a package of modules and a static library. */
#include <xcc/build.h>

void build(struct xcc_build *b)
{
	struct xcc_artifact *lib = xcc_static_library(b, "small");
	xcc_sources(lib, "lib");
	if (xcc_option_bool(b, "install-lib", "install the library (then it is built whole)", false))
		xcc_install(lib);
	struct xcc_artifact *app = xcc_executable(b, "app");
	xcc_sources(app, "src");
	xcc_include_dir(app, "lib");
	xcc_package(app, "deps/mathx");
	xcc_include_dir(app, "mods");  /* (modules imported from here are compiled with it, as used) */
	xcc_link_artifact(app, lib);
	xcc_install(app);
	struct xcc_step *run = xcc_step(b, "run", "run it");
	xcc_step_run(run, app, NULL);
}
