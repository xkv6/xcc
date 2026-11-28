/* A qualified version of a struct made while it was incomplete is the same type once it is complete. */
struct s;
int f(const struct s *p);
enum e;
volatile enum e *g(void);
struct s { int a; };
enum e { E0, E1 };
int f(const struct s *p) { return p->a; }
volatile enum e *g(void) { return 0; }
