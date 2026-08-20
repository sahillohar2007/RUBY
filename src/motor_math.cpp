// ============================================================================
// motor_math.cpp
// ============================================================================

#include "motor_math.h"
#include <Arduino.h>   // for constrain()

PidResult pidStep(float setpoint, float measurement, float integral, float previousError,
                   float kp, float ki, float kd, float dtSeconds,
                   float outMin, float outMax) {
  float error = setpoint - measurement;
  float newIntegral = integral + error * dtSeconds;
  float derivative = (dtSeconds > 0) ? (error - previousError) / dtSeconds : 0;
  float output = kp * error + ki * newIntegral + kd * derivative;
  output = constrain(output, outMin, outMax);
  return PidResult{ output, newIntegral, error };
}

DiffDrive mixDifferential(float throttle, float turn, float outMin, float outMax) {
  float left = constrain(throttle + turn, outMin, outMax);
  float right = constrain(throttle - turn, outMin, outMax);
  return DiffDrive{ left, right };
}

QuadMix mixQuadX(float throttle, float roll, float pitch, float yaw, float outMin, float outMax) {
  QuadMix m;
  m.m1 = constrain(throttle - roll + pitch - yaw, outMin, outMax);
  m.m2 = constrain(throttle + roll + pitch + yaw, outMin, outMax);
  m.m3 = constrain(throttle + roll - pitch - yaw, outMin, outMax);
  m.m4 = constrain(throttle - roll - pitch + yaw, outMin, outMax);
  return m;
}
