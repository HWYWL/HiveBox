//! `imu`：QMI8658 六轴的读数，一次一行。
//!
//! 这条命令存在的理由只有一个：**判方向之前得先知道芯片怎么装的**。加速度计的三个轴在芯片
//! 丝印上是固定的，可芯片焊在板子上的朝向、板子和屏幕的朝向，三者之间没有必然关系 —— 所以
//! 与其猜，不如把数字打出来：立着、躺着、倒过来各敲一次，哪个轴接近 ±1 就是哪一个。
//!
//! 桌面版没有这个芯片，命令会直说（`cfg` 那一半），而不是编一组漂亮的假数字。

use super::Command;
use crate::shell::TerminalModel;

pub struct ImuCommand;

impl Command for ImuCommand {
    fn name(&self) -> &'static str {
        "imu"
    }

    fn description(&self) -> &'static str {
        "Read the QMI8658 accelerometer and gyroscope (imu / imu accel / imu gyro)"
    }

    fn execute(&self, state: &mut TerminalModel, args: &[&str]) {
        let what = args.first().copied().unwrap_or("both");

        if !matches!(what, "both" | "accel" | "gyro") {
            state.push_output("Usage: imu [accel | gyro]");
            return;
        }

        match reading() {
            Some(reading) => {
                if what != "gyro" {
                    state.push_output(&format!(
                        "accel (g):   x {:+.3}   y {:+.3}   z {:+.3}   |a| {:.3}",
                        reading.accel.0,
                        reading.accel.1,
                        reading.accel.2,
                        magnitude(reading.accel)
                    ));
                }

                if what != "accel" {
                    state.push_output(&format!(
                        "gyro (dps):  x {:+.1}   y {:+.1}   z {:+.1}",
                        reading.gyro.0, reading.gyro.1, reading.gyro.2
                    ));
                }

                if what != "gyro" {
                    state.push_output(&format!("gravity on: {}", dominant(reading.accel)));
                    state.push_output(&format!("screen:      {}°", reading.rotation * 90));
                }
            }
            None => state.push_output("这块板子上没有可用的 QMI8658（或它没应答）。"),
        }
    }
}

fn magnitude(accel: (f32, f32, f32)) -> f32 {
    (accel.0 * accel.0 + accel.1 * accel.1 + accel.2 * accel.2).sqrt()
}

/// 哪个轴上有重力，正负如何 —— 自动旋转就是靠这一句判的。
fn dominant(accel: (f32, f32, f32)) -> &'static str {
    let (x, y, z) = accel;

    let axes = [(x, "+x", "-x"), (y, "+y", "-y"), (z, "+z", "-z")];
    let (value, positive, negative) = axes
        .into_iter()
        .max_by(|a, b| a.0.abs().total_cmp(&b.0.abs()))
        .expect("三个轴");

    if value.abs() < 0.5 {
        return "无（在自由落体，或者数字不对）";
    }

    if value > 0.0 {
        positive
    } else {
        negative
    }
}

/// 一次读数。
struct Reading {
    accel: (f32, f32, f32),
    gyro: (f32, f32, f32),
    /// 画面当前转了几档（0..3，每档 90°）。屏幕上的样子和这个数字对不上，就是映射错了。
    rotation: i32,
}

#[cfg(target_os = "espidf")]
fn reading() -> Option<Reading> {
    extern "C" {
        fn hal_imu_read_accel(x_g: *mut f32, y_g: *mut f32, z_g: *mut f32) -> i32;
        fn hal_imu_read_gyro(x_dps: *mut f32, y_dps: *mut f32, z_dps: *mut f32) -> i32;
        fn hal_display_get_rotation() -> i32;
    }

    let (mut ax, mut ay, mut az) = (0.0f32, 0.0f32, 0.0f32);
    let (mut gx, mut gy, mut gz) = (0.0f32, 0.0f32, 0.0f32);

    // 0 是 ESP_OK。
    if unsafe { hal_imu_read_accel(&mut ax, &mut ay, &mut az) } != 0 {
        return None;
    }

    if unsafe { hal_imu_read_gyro(&mut gx, &mut gy, &mut gz) } != 0 {
        return None;
    }

    Some(Reading {
        accel: (ax, ay, az),
        gyro: (gx, gy, gz),
        rotation: unsafe { hal_display_get_rotation() },
    })
}

#[cfg(not(target_os = "espidf"))]
fn reading() -> Option<Reading> {
    None
}
