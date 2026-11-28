package io.github.iamwilmar.mhriseport;

import android.app.Activity;
import android.hardware.Sensor;
import android.hardware.SensorEvent;
import android.hardware.SensorEventListener;
import android.hardware.SensorManager;
import android.view.Display;
import android.view.Surface;

// The device's gyroscope and accelerometer for the game's motion controls (the console's six-axis sensor, hid.cpp):
// each gyroscope sample goes to the runtime with the latest acceleration, in the screen's axes whichever way the device
// is turned (x to the right, y up, z out of the screen), in rad/s and m/s². Listens only while the game is in front.
final class Motion implements SensorEventListener {
    private final Activity activity;
    private final SensorManager manager;
    private final Sensor gyro, accel;
    private final float[] lastAccel = {0f, 0f, SensorManager.GRAVITY_EARTH};  // (lying flat until the first sample)
    private int rotation = Surface.ROTATION_0, samples;
    private boolean listening;

    Motion(Activity activity) {
        this.activity = activity;
        manager = (SensorManager) activity.getSystemService(Activity.SENSOR_SERVICE);
        gyro = manager != null ? manager.getDefaultSensor(Sensor.TYPE_GYROSCOPE) : null;
        accel = manager != null ? manager.getDefaultSensor(Sensor.TYPE_ACCELEROMETER) : null;
    }

    boolean available() {
        return gyro != null;
    }

    void start() {
        if (listening || gyro == null) return;
        updateRotation();
        manager.registerListener(this, gyro, SensorManager.SENSOR_DELAY_GAME);
        if (accel != null) manager.registerListener(this, accel, SensorManager.SENSOR_DELAY_GAME);
        listening = true;
    }

    void stop() {
        if (!listening) return;
        manager.unregisterListener(this);
        listening = false;
    }

    private void updateRotation() {
        Display display = activity.getDisplay();
        if (display != null) rotation = display.getRotation();
    }

    @Override
    public void onSensorChanged(SensorEvent e) {
        if ((++samples & 63) == 0) updateRotation();  // (a few times a second: the device may be turned round)
        // The device's axes to the screen's: ROTATION_90 is the device turned a quarter counter-clockwise (its top to the
        // left), so the screen's right is the device's down and the screen's up is the device's right.
        final float x = e.values[0], y = e.values[1], z = e.values[2];
        final float sx, sy;
        switch (rotation) {
            case Surface.ROTATION_90: sx = -y; sy = x; break;
            case Surface.ROTATION_180: sx = -x; sy = -y; break;
            case Surface.ROTATION_270: sx = y; sy = -x; break;
            default: sx = x; sy = y; break;
        }
        if (e.sensor.getType() == Sensor.TYPE_ACCELEROMETER) {
            lastAccel[0] = sx;
            lastAccel[1] = sy;
            lastAccel[2] = z;
        } else {
            GameActivity.nativeMotion(sx, sy, z, lastAccel[0], lastAccel[1], lastAccel[2], e.timestamp);
        }
    }

    @Override
    public void onAccuracyChanged(Sensor sensor, int accuracy) {}
}
