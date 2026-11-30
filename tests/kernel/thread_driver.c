#include <pthread.h>

extern void *worker(void *);
extern int verify(void);

int main(void)
{
	pthread_t threads[4];
	for (int i = 0; i < 4; i++)
		if (pthread_create(&threads[i], 0, worker, 0))
			return 1;
	for (int i = 0; i < 4; i++)
		if (pthread_join(threads[i], 0))
			return 2;
	return !verify();
}
