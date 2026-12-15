// Compiled with the float ABI of float.alloy, and calls back into it.
float halve(float x);

float scale(float x, float k) { return x * k; }

float quarter_of_double(float x) { return halve(halve(x * 2.0f)); }
