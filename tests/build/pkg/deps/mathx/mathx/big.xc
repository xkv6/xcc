module mathx::big;
/* nothing of this file is used */
long big_table[4096];
long sum_big(void) { long s = 0; for (int i = 0; i < 4096; i++) s += big_table[i]; return s; }
