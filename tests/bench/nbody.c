/* Structs of doubles, sqrt, many live float values. */
#include <stdio.h>
#include <math.h>
struct body { double x, y, z, vx, vy, vz, m; };
static struct body bodies[5] = {
	{ 0, 0, 0, 0, 0, 0, 39.47841760435743 },
	{ 4.84, -1.16, -0.10, 0.606, 2.81, -0.02, 0.037 },
	{ 8.34, 4.12, -0.40, -1.01, 1.82, 0.008, 0.011 },
	{ 12.89, -15.11, -0.22, 1.08, 0.86, -0.01, 0.0017 },
	{ 15.37, -25.91, 0.17, 0.97, 0.59, -0.03, 0.002 },
};
static void advance(int n, double dt)
{
	for (int i = 0; i < n; i++) {
		struct body *b = &bodies[i];
		for (int j = i + 1; j < n; j++) {
			struct body *c = &bodies[j];
			double dx = b->x - c->x, dy = b->y - c->y, dz = b->z - c->z;
			double d2 = dx * dx + dy * dy + dz * dz;
			double mag = dt / (d2 * sqrt(d2));
			b->vx -= dx * c->m * mag; b->vy -= dy * c->m * mag; b->vz -= dz * c->m * mag;
			c->vx += dx * b->m * mag; c->vy += dy * b->m * mag; c->vz += dz * b->m * mag;
		}
	}
	for (int i = 0; i < n; i++) {
		bodies[i].x += dt * bodies[i].vx;
		bodies[i].y += dt * bodies[i].vy;
		bodies[i].z += dt * bodies[i].vz;
	}
}
static double energy(int n)
{
	double e = 0;
	for (int i = 0; i < n; i++) {
		struct body *b = &bodies[i];
		e += 0.5 * b->m * (b->vx * b->vx + b->vy * b->vy + b->vz * b->vz);
		for (int j = i + 1; j < n; j++) {
			double dx = b->x - bodies[j].x, dy = b->y - bodies[j].y, dz = b->z - bodies[j].z;
			e -= b->m * bodies[j].m / sqrt(dx * dx + dy * dy + dz * dz);
		}
	}
	return e;
}
int main(void)
{
	printf("%.9f\n", energy(5));
	for (int i = 0; i < 3000000; i++)
		advance(5, 0.01);
	printf("%.9f\n", energy(5));
	return 0;
}
