/*
mouth_curve.h - how far a mouth is open during a recording
Copyright (C) 2026 PrimeXT contributors

This program is free software: you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation, either version 3 of the License, or
(at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.
*/

#ifndef MOUTH_CURVE_H
#define MOUTH_CURVE_H

// independent of the engine, tested in tests/mouth_curve_test.c

#define MOUTH_CURVE_RATE	100	// values per second

int MouthCurve_Length( int samples, int rate );

// samples are signed with 8 or 16 bit, work has MouthCurve_Length() * 2 floats,
// curve gets MouthCurve_Length() values from 0 (closed) to 255 (open)
void MouthCurve_Build( const void *data, int width, int channels, int rate, int samples, float *work, unsigned char *curve );

#endif // MOUTH_CURVE_H
