define double @dot3(double %a0, double %a1, double %a2, double %b0, double %b1, double %b2) {
entry:
  %p0 = fmul double %a0, %b0
  %p1 = fmul double %a1, %b1
  %s1 = fadd double %p0, %p1
  %p2 = fmul double %a2, %b2
  %s2 = fadd double %s1, %p2
  ret double %s2
}
