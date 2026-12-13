/* Interface of the loader test (runtime/vita/codetest) */
#ifndef CODETEST_API_H
#define CODETEST_API_H
typedef struct CodeTestApi {
	double (*sqrt_)(double);
	int (*log)(const char *fmt, ...);
} CodeTestApi;
#endif
