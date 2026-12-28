// SPDX-License-Identifier: GPL-3.0-or-later
//! The same bounded retry budget covers initial attach, bind and presentation.
//! Replacing the Android Surface or successfully presenting starts a new budget.
pub(crate) const CONTEXT_LOST: i32 = 0x300e;
const BAD_SURFACE: i32 = 0x300d;
pub(crate) const BAD_WINDOW: i32 = 0x300b;

pub(crate) fn can_recover(code: i32, failures: u8) -> bool {
    failures <= 3 && matches!(code, CONTEXT_LOST | BAD_SURFACE | BAD_WINDOW)
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn temporary_window_loss_is_bounded_and_configuration_errors_are_final() {
        for code in [CONTEXT_LOST, BAD_SURFACE, BAD_WINDOW] {
            for attempt in 1..=3 {
                assert!(can_recover(code, attempt));
            }
            assert!(!can_recover(code, 4));
        }
        assert!(!can_recover(0x3005, 1));
        assert!(!can_recover(0x3003, 1));
    }
}
