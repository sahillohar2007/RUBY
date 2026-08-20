// ============================================================================
// motor_math.h
//
// PID controller + motor-mixing math — pure utility functions, NOT wired to
// voice tags (a PID loop is something your own code runs continuously, not
// a one-shot voice command). Handy if you build a line-follower, balancing
// bot, or drone-style mixer later. Not part of the component registry since
// it has no tags and no persisted hardware state of its own.
// ============================================================================

#ifndef MOTOR_MATH_H
#define MOTOR_MATH_H

struct PidResult {
  float output;
  float integral;
  float error;
};

// One PID step. Call this every loop iteration of your own control loop,
// carrying `integral` and `previousError` forward between calls.
PidResult pidStep(float setpoint, float measurement, float integral, float previousError,
                   float kp, float ki, float kd, float dtSeconds,
                   float outMin = -1.0f, float outMax = 1.0f);

struct DiffDrive { float left; float right; };
DiffDrive mixDifferential(float throttle, float turn, float outMin = -1.0f, float outMax = 1.0f);

struct QuadMix { float m1; float m2; float m3; float m4; };
QuadMix mixQuadX(float throttle, float roll, float pitch, float yaw, float outMin = -1.0f, float outMax = 1.0f);

#endif
