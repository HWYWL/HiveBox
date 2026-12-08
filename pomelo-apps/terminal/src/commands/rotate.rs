//! `rotate`：手动把画面转 90° 的整数倍。
//!
//! 自动转向（`hal_imu_start_autorotate`）靠重力判方向，而重力判据在平放时故意不动作 ——
//! 于是「屏幕到底能不能转」这件事在桌面上是验不出来的。这条命令把手动那一半补上：不碰板子，
//! 也能让面板转一次，一眼看出是「判错了方向」还是「面板根本没照做」。
//!
//! 它也是给最终用户的：有人就是想把画面锁在一个方向，与其等传感器，不如说一声。

use super::Command;
use crate::shell::TerminalModel;

pub struct RotateCommand;

impl Command for RotateCommand {
    fn name(&self) -> &'static str {
        "rotate"
    }

    fn description(&self) -> &'static str {
        "Turn the screen by a quarter turn (rotate / rotate 90 / rotate 180 / rotate 270)"
    }

    fn execute(&self, state: &mut TerminalModel, args: &[&str]) {
        let Some(argument) = args.first() else {
            state.push_output(&format!("画面方向: {}°", current() * 90));
            state.push_output("Usage: rotate <0 | 90 | 180 | 270 | auto | up>");
            return;
        };

        if *argument == "up" {
            match orient_up() {
                Ok(()) => {
                    state.push_output("记下了：现在这个姿势就是正立（已保存，重启后仍然有效）。");
                    state.push_output("自动转向已恢复。");
                }
                Err(()) => state.push_output("标定失败：盒子现在是平放的，或者 IMU 没有应答。立起来再试。"),
            }
            return;
        }

        if *argument == "auto" {
            resume_autorotate();
            state.push_output("自动转向已恢复：画面跟着盒子走。");
            return;
        }

        let Ok(degrees) = argument.parse::<i32>() else {
            state.push_output("Usage: rotate <0 | 90 | 180 | 270 | auto | up>");
            return;
        };

        if !matches!(degrees, 0 | 90 | 180 | 270) {
            state.push_output("Usage: rotate <0 | 90 | 180 | 270 | auto | up>");
            return;
        }

        // 手动指定方向就把自动转向关掉：否则传感器下一秒就把人的选择覆盖回去了。
        suspend_autorotate();

        match apply(degrees / 90) {
            Ok(()) => {
                state.push_output(&format!("画面方向: {}°（自动转向已暂停，重启后恢复）", degrees));
            }
            Err(()) => state.push_output("这块板子转不了方向（面板没应答）。"),
        }
    }
}

#[cfg(target_os = "espidf")]
fn current() -> i32 {
    extern "C" {
        fn hal_display_get_rotation() -> i32;
    }

    unsafe { hal_display_get_rotation() }
}

#[cfg(target_os = "espidf")]
fn apply(quarter_turns: i32) -> Result<(), ()> {
    extern "C" {
        fn hal_display_set_rotation(quarter_turns: i32) -> i32;
    }

    // 0 是 ESP_OK。
    match unsafe { hal_display_set_rotation(quarter_turns) } {
        0 => Ok(()),
        _ => Err(()),
    }
}

#[cfg(target_os = "espidf")]
fn suspend_autorotate() {
    extern "C" {
        fn hal_imu_set_autorotate(enabled: bool);
    }

    unsafe { hal_imu_set_autorotate(false) }
}

#[cfg(target_os = "espidf")]
fn resume_autorotate() {
    extern "C" {
        fn hal_imu_set_autorotate(enabled: bool);
    }

    unsafe { hal_imu_set_autorotate(true) }
}

#[cfg(target_os = "espidf")]
fn orient_up() -> Result<(), ()> {
    extern "C" {
        fn hal_imu_orient_up() -> i32;
    }

    // 0 是 ESP_OK。
    match unsafe { hal_imu_orient_up() } {
        0 => Ok(()),
        _ => Err(()),
    }
}

#[cfg(not(target_os = "espidf"))]
fn suspend_autorotate() {}

#[cfg(not(target_os = "espidf"))]
fn orient_up() -> Result<(), ()> {
    Err(())
}

#[cfg(not(target_os = "espidf"))]
fn resume_autorotate() {}

#[cfg(not(target_os = "espidf"))]
fn current() -> i32 {
    0
}

#[cfg(not(target_os = "espidf"))]
fn apply(_quarter_turns: i32) -> Result<(), ()> {
    Err(())
}
