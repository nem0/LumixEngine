#pragma once

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

static double bench_now_ms(void) {
	LARGE_INTEGER frequency, counter;
	QueryPerformanceFrequency(&frequency);
	QueryPerformanceCounter(&counter);
	return counter.QuadPart * 1000.0 / frequency.QuadPart;
}
