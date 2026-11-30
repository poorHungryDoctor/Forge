extern "C" double dot3(double a0, double a1, double a2, double b0, double b1, double b2)
{
    return (a0 * b0 + a1 * b1) + a2 * b2;
}

extern "C" double cross_x(double a1, double a2, double b1, double b2)
{
    return a1 * b2 - a2 * b1;
}

extern "C" double cross_y(double a2, double a0, double b2, double b0)
{
    return a2 * b0 - a0 * b2;
}

extern "C" double cross_z(double a0, double a1, double b0, double b1)
{
    return a0 * b1 - a1 * b0;
}

extern "C" double matvec_row0(double x, double y, double z)
{
    return (x + 2 * y) + 3 * z;
}

extern "C" double matvec_row1(double x, double y, double z)
{
    return (-4 * x + 5 * y) - 6 * z;
}

extern "C" double matvec_row2(double x, double y, double z)
{
    return (7 * x - 8 * y) + 9 * z;
}
