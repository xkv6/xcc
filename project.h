#ifndef PROJECT_H
#define PROJECT_H

/*
 * `xcc build`: the project's build.c is compiled with the build runtime
 * (lib/xcc_build.c), run to get the graph of what to build, and the graph
 * executed: compilations in parallel (threads sharing the files read),
 * objects cached in .xcc-cache/ by the contents of everything they were
 * made from, archives and links redone only when their inputs changed.
 * argv[0] is "build".
 */
int project_main(int argc, char **argv);

#endif
