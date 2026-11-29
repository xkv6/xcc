/* A demo project for `xcc build`: a library, an executable linking it, an option, a run step. */
#include <xcc/build.h>

void build(struct xcc_build *b)
{
	const char *greeting = xcc_option(b, "greeting", "what the app says", "hello");
	bool loud = xcc_option_bool(b, "loud", "shout it", false);

	struct xcc_artifact *util = xcc_static_library(b, "util");
	xcc_sources(util, "src/util");
	xcc_include_dir(util, "src");

	struct xcc_artifact *app = xcc_executable(b, "app");
	xcc_source(app, "src/main.c");
	xcc_include_dir(app, "src");
	xcc_define(app, "GREETING", greeting);
	if (loud)
		xcc_define(app, "LOUD", NULL);
	xcc_flag(app, "-Wall");
	xcc_link_artifact(app, util);
	xcc_link_library(app, "m");
	xcc_install(app);

	struct xcc_step *run = xcc_step(b, "run", "build and run the app");
	xcc_step_run(run, app, (const char *[]){ "world", NULL });
}
