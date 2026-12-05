double dot3(double a0, double a1, double a2, double b0, double b1, double b2)
{
    return a0 * b0 + a1 * b1 + a2 * b2;
}

double horner(double x)
{
    return 1 + x * (0.5 + x * (0.25 + x * 0.125));
}

float dot3f(float a0, float a1, float a2, float b0, float b1, float b2)
{
    return a0 * b0 + a1 * b1 + a2 * b2;
}
