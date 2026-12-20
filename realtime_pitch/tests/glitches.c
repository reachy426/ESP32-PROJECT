#include "../src/path.h"
#include <math.h>
#include <stdio.h>
#include <assert.h>

// A continuous sine should have no impulsive second differences at block edges.
int main(int argc, char **argv)
{
    const double notes[] = {110, 145, 198, 250, 300};
    double phase = 0, prev = 0, slope = 0, worst = 0, peak = 0;
    float x[BLOCK];
    path_command('3');
    path_command('R');
    if (argc > 1) path_command(argv[1][0]);
    for (int n = 0; n < 2500; n++) {
        double hz = notes[n / 500] + 1.5 * sin(n * 0.054);
        for (int i = 0; i < BLOCK; i++) {
            phase += 6.28318530718 * hz / RATE;
            x[i] = (0.25 + 0.1 * sin(phase * 0.037)) * sin(phase);
        }
        path_process(x);
        for (int i = 0; i < BLOCK; i++) {
            double d = x[i] - prev;
            if (n % 500 > 100) worst = fmax(worst, fabs(d - slope));
            peak = fmax(peak, fabs(x[i]));
            slope = d;
            prev = x[i];
        }
    }
    Meter m = path_meter(1);
    fprintf(stderr, "peak %.6f, max second difference %.6f, trips %u\n", peak, worst, m.trips);
    assert(!m.trips && peak > 0.05 && peak <= 0.0625 && worst < 0.0005);
    // Repeatedly return to concert A after 210 ms sharp. Include single
    // sample impulses on block boundaries, not just smooth test tones.
    path_command('B');
    double power = 0;
    worst = 0;
    for (int n = 0; n < 2400; n++) {
        double hz = 220 * exp2((n % 400 < 105 ? 25 : 0) / 1200.);
        for (int i = 0; i < BLOCK; i++) {
            phase += 6.28318530718 * hz / RATE;
            x[i] = .008 * (sin(phase) + .35*sin(2*phase) + .2*sin(3*phase));
        }
        if (n % 500 == 0) x[0] += .07f;
        path_process(x);
        for (int i = 0; i < BLOCK; i++) {
            double d = x[i] - prev;
            if (n > 400) worst = fmax(worst, fabs(d - slope));
            slope = d;
            prev = x[i];
            power += x[i]*x[i];
        }
        if (n % 2) {
            if (n > 400) assert(sqrt(power / (2*BLOCK)) > .005);
            power = 0;
        }
    }
    fprintf(stderr, "release and impulses: max second difference %.6f\n", worst);
    assert(worst < .001);
    for (int n = 0; n < 3; n++) {
        for (int i = 0; i < BLOCK; i++) x[i] = 0.95f;
        path_process(x);
    }
    assert(path_meter(0).mode == 'M');
    for (int i = 0; i < BLOCK; i++) assert(x[i] == 0);
}
