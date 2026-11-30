#pragma once

// Height of the geoid (mean sea level) above the WGS84 ellipsoid, in metres.
// FLARM and ADS-L transmit altitudes above the ellipsoid; APRS, the web UI and
// FANET count from sea level: altitude = ellipsoid altitude - this.
//
// EGM96 on a 2.5 degree grid, bilinear: about 1.3 m RMS over Europe, 2 m in the
// Alps, below what GNSS altitudes are good for.
float geoid_separation(float lat, float lon);
