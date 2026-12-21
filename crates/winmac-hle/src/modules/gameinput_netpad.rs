//! `WINMAC_NET_PAD=1`: host slot 0 is the pad an iPhone sends over UDP — the
//! GTA6 Stream app carrying a controller to this Mac. 16 bytes, big-endian:
//!
//! ```text
//! 0   u16  magic 0x4750
//! 2   u16  buttons: 0 A, 1 B, 2 X, 3 Y, 4 Up, 5 Down, 6 Left, 7 Right,
//!                   8 LB, 9 RB, 10 LS, 11 RS, 12 Menu, 13 View
//! 4   i16  left_x   (-32767..32767)
//! 6   i16  left_y   (up positive)
//! 8   i16  right_x
//! 10  i16  right_y
//! 12  u16  left_trigger  (0..65535)
//! 14  u16  right_trigger (0..65535)
//! ```

use std::net::UdpSocket;
use std::sync::{Mutex, OnceLock};
use std::time::{Duration, Instant};

use super::{
    PadState, A, B, DOWN, LEFT, LEFT_SHOULDER, LEFT_STICK, MENU, RIGHT, RIGHT_SHOULDER,
    RIGHT_STICK, UP, VIEW, X, Y,
};

/// The port the iPhone app sends to.
pub(super) const PORT: u16 = 19876;
const MAGIC: u16 = 0x4750;
const PACKET: usize = 16;
/// A pad not heard from for this long is gone: sticks zero, buttons up.
const STALE: Duration = Duration::from_millis(1500);

static PAD: OnceLock<Mutex<Option<(PadState, Instant)>>> = OnceLock::new();

/// `WINMAC_NET_PAD` (off unless set; empty, `0` or `off` also leaves it off).
fn enabled() -> bool {
    static ON: OnceLock<bool> = OnceLock::new();
    *ON.get_or_init(|| {
        let on = std::env::var("WINMAC_NET_PAD")
            .is_ok_and(|v| !matches!(v.trim().to_ascii_lowercase().as_str(), "" | "0" | "off"));
        if on {
            tracing::info!(
                port = PORT,
                "net pad: host slot 0 reads the iPhone's pad over UDP (WINMAC_NET_PAD)"
            );
        }
        on
    })
}

/// The phone's pad while a packet has arrived within the last second and a half.
pub(super) fn snapshot() -> Option<PadState> {
    if !enabled() {
        return None;
    }
    let cell = PAD.get_or_init(|| {
        listen();
        Mutex::new(None)
    });
    let guard = cell.lock().unwrap_or_else(|e| e.into_inner());
    let (pad, at) = guard.as_ref()?;
    (at.elapsed() < STALE).then_some(*pad)
}

/// One listener for the life of the process: packets are kept in `PAD`.
fn listen() {
    let spawned = std::thread::Builder::new().name("netpad".into()).spawn(|| {
        let socket = match UdpSocket::bind(("0.0.0.0", PORT)) {
            Ok(socket) => socket,
            Err(error) => {
                tracing::warn!(error = %error, "net pad: cannot bind UDP {PORT}");
                return;
            }
        };
        let mut packet = [0u8; PACKET];
        let mut attached = false;
        loop {
            match socket.recv_from(&mut packet) {
                Ok((PACKET, _)) => {
                    if let Some(pad) = decode(&packet) {
                        if !attached {
                            attached = true;
                            tracing::info!("net pad: iPhone pad attached");
                        }
                        let cell = PAD.get_or_init(|| Mutex::new(None));
                        *cell.lock().unwrap_or_else(|e| e.into_inner()) =
                            Some((pad, Instant::now()));
                    }
                }
                Ok(_) => {}
                Err(error) => {
                    tracing::warn!(error = %error, "net pad: receive failed");
                    std::thread::sleep(Duration::from_millis(200));
                }
            }
        }
    });
    if let Err(error) = spawned {
        tracing::warn!(error = %error, "net pad: cannot start the receiver thread");
    }
}

/// One 16-byte packet as the host's pad reading, or `None` if it is not ours.
pub(super) fn decode(packet: &[u8; PACKET]) -> Option<PadState> {
    if u16::from_be_bytes([packet[0], packet[1]]) != MAGIC {
        return None;
    }
    const MAP: [(u16, u32); 14] = [
        (1 << 0, A),
        (1 << 1, B),
        (1 << 2, X),
        (1 << 3, Y),
        (1 << 4, UP),
        (1 << 5, DOWN),
        (1 << 6, LEFT),
        (1 << 7, RIGHT),
        (1 << 8, LEFT_SHOULDER),
        (1 << 9, RIGHT_SHOULDER),
        (1 << 10, LEFT_STICK),
        (1 << 11, RIGHT_STICK),
        (1 << 12, MENU),
        (1 << 13, VIEW),
    ];
    let bits = u16::from_be_bytes([packet[2], packet[3]]);
    let buttons = MAP
        .iter()
        .filter(|(from, _)| bits & from != 0)
        .fold(0, |all, (_, to)| all | to);
    let stick = |high: usize, low: usize| {
        (f32::from(i16::from_be_bytes([packet[high], packet[low]])) / 32767.0).clamp(-1.0, 1.0)
    };
    let trigger = |high: usize, low: usize| {
        f32::from(u16::from_be_bytes([packet[high], packet[low]])) / 65535.0
    };
    Some(PadState {
        buttons,
        left_trigger: trigger(12, 13),
        right_trigger: trigger(14, 15),
        left_x: stick(4, 5),
        left_y: stick(6, 7),
        right_x: stick(8, 9),
        right_y: stick(10, 11),
    })
}

#[cfg(test)]
mod tests {
    use super::*;

    fn packet(buttons: u16, lx: i16, ly: i16, rx: i16, ry: i16, lt: u16, rt: u16) -> [u8; PACKET] {
        let mut p = [0u8; PACKET];
        p[0..2].copy_from_slice(&MAGIC.to_be_bytes());
        p[2..4].copy_from_slice(&buttons.to_be_bytes());
        p[4..6].copy_from_slice(&lx.to_be_bytes());
        p[6..8].copy_from_slice(&ly.to_be_bytes());
        p[8..10].copy_from_slice(&rx.to_be_bytes());
        p[10..12].copy_from_slice(&ry.to_be_bytes());
        p[12..14].copy_from_slice(&lt.to_be_bytes());
        p[14..16].copy_from_slice(&rt.to_be_bytes());
        p
    }

    #[test]
    fn buttons_sticks_and_triggers_decode() {
        let pad = decode(&packet(
            0b01 | 1 << 7 | 1 << 12,
            32767,
            -32767,
            16384,
            0,
            65535,
            0,
        ))
        .unwrap();
        assert_eq!(pad.buttons, A | RIGHT | MENU);
        assert_eq!(pad.left_x, 1.0);
        assert_eq!(pad.left_y, -1.0);
        assert!((pad.right_x - 0.5).abs() < 0.001);
        assert_eq!(pad.right_y, 0.0);
        assert_eq!(pad.left_trigger, 1.0);
        assert_eq!(pad.right_trigger, 0.0);
    }

    #[test]
    fn a_packet_without_the_magic_is_ignored() {
        let mut p = packet(0b1, 0, 0, 0, 0, 0, 0);
        p[0] = 0;
        assert!(decode(&p).is_none());
    }
}
