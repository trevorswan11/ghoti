/* mingw-w64 15 declares hypotf for ucrt but defines it nowhere, where 14's libmingwex did */
float __cdecl _hypotf(float x, float y);

float __cdecl hypotf(float x, float y) { return _hypotf(x, y); }
