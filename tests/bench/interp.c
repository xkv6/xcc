/* A bytecode interpreter: a dense switch in a hot loop. */
#include <stdio.h>
enum { PUSH, ADD, SUB, MUL, DUP, SWAP, JNZ, DEC, POP, LOAD, STORE, XOR, SHL, SHR, AND, HALT };
static long run(const int *code, long *mem)
{
	long stack[64];
	int sp = 0, pc = 0;
	for (;;) {
		int op = code[pc++];
		switch (op) {
		case PUSH: stack[sp++] = code[pc++]; break;
		case ADD: sp--; stack[sp - 1] += stack[sp]; break;
		case SUB: sp--; stack[sp - 1] -= stack[sp]; break;
		case MUL: sp--; stack[sp - 1] *= stack[sp]; break;
		case DUP: stack[sp] = stack[sp - 1]; sp++; break;
		case SWAP: { long t = stack[sp - 1]; stack[sp - 1] = stack[sp - 2]; stack[sp - 2] = t; break; }
		case JNZ: { int target = code[pc++]; if (stack[--sp]) pc = target; break; }
		case DEC: stack[sp - 1]--; break;
		case POP: sp--; break;
		case LOAD: stack[sp - 1] = mem[stack[sp - 1] & 15]; break;
		case STORE: sp -= 2; mem[stack[sp + 1] & 15] = stack[sp]; break;
		case XOR: sp--; stack[sp - 1] ^= stack[sp]; break;
		case SHL: sp--; stack[sp - 1] <<= stack[sp] & 31; break;
		case SHR: sp--; stack[sp - 1] = (unsigned long)stack[sp - 1] >> (stack[sp] & 31); break;
		case AND: sp--; stack[sp - 1] &= stack[sp]; break;
		case HALT: return stack[sp - 1];
		}
	}
}
int main(void)
{
	/* counter at mem[0]; acc = acc * 31 ^ counter, mixed through shifts */
	static const int code[] = {
		PUSH, 30000000, PUSH, 0, STORE,           /* mem[0] = n */
		PUSH, 7, PUSH, 1, STORE,                  /* mem[1] = acc */
		/* loop (10): */
		PUSH, 1, LOAD, PUSH, 31, MUL, PUSH, 0, LOAD, XOR,
		DUP, PUSH, 7, SHR, XOR, PUSH, 0xffffff, AND, PUSH, 1, STORE,
		PUSH, 0, LOAD, DEC, DUP, PUSH, 0, STORE, JNZ, 10,
		PUSH, 1, LOAD, HALT,
	};
	long mem[16] = { 0 };
	printf("%ld\n", run(code, mem));
	return 0;
}
