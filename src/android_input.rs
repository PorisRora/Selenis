// SPDX-License-Identifier: GPL-3.0-or-later
//! Android sends contact moves, not desktop mouse hover. A pointer can still
//! be physically down on the SurfaceView after it has left the game viewport.
use crate::runtime::{Input, Result};

#[derive(Default)]
pub(crate) struct TouchSequence {
    contacts: Vec<i32>,
    cancelled: bool,
}

impl TouchSequence {
    pub(crate) fn reset(&mut self) {
        self.contacts.clear();
        self.cancelled = false;
    }

    pub(crate) fn translate(
        &mut self,
        action: i32,
        id: i32,
        point: Option<[f32; 2]>,
    ) -> Result<Option<Input>> {
        match action {
            0 => {
                if self.contacts.is_empty() {
                    self.cancelled = false;
                }
                if self.contacts.len() >= 32 || self.contacts.contains(&id) {
                    return Ok(None);
                }
                self.contacts.push(id);
            }
            1 | 2 => {
                let Some(i) = self.contacts.iter().position(|&p| p == id) else {
                    return Ok(None);
                };
                if action == 2 {
                    self.contacts.swap_remove(i);
                }
            }
            3 => {
                self.reset();
                return Ok(Some(Input::CancelTouches));
            }
            _ => return Err("invalid pointer action".into()),
        }

        // Only a new gesture may re-enter. Keep counting fingers (including
        // late pointer-downs) until the last up, but cancel the runtime once.
        if self.cancelled {
            return Ok(None);
        }
        let Some([x, y]) = point else {
            self.cancelled = true;
            return Ok(Some(Input::CancelTouches));
        };
        Ok(Some(match action {
            0 => Input::Down { id, x, y },
            1 => Input::Move { id, x, y },
            _ => Input::Up { id, x, y },
        }))
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::session::Viewport;

    #[test]
    fn bar_entry_drops_moves_and_up_until_a_new_contact() {
        let view = Viewport::new([1920, 1080], [2400, 1080], false).unwrap();
        let inside = view.map(250., 8.);
        let bar = view.map(239., 8.);
        let mut touches = TouchSequence::default();
        for origin in [bar, inside] {
            let begin = touches.translate(0, 1, origin).unwrap();
            if origin.is_some() {
                assert!(matches!(begin, Some(Input::Down { .. })));
                assert!(matches!(
                    touches.translate(1, 1, bar),
                    Ok(Some(Input::CancelTouches))
                ));
            } else {
                assert!(matches!(begin, Some(Input::CancelTouches)));
            }
            for action in [1, 1, 2] {
                assert!(touches.translate(action, 1, inside).unwrap().is_none());
            }
        }
        assert!(matches!(
            touches.translate(0, 1, inside),
            Ok(Some(Input::Down { .. }))
        ));
        assert!(matches!(
            touches.translate(2, 1, inside),
            Ok(Some(Input::Up { .. }))
        ));
    }

    #[test]
    fn multi_touch_cancels_as_a_unit_and_real_cancel_resets_ids() {
        let mut touches = TouchSequence::default();
        let pt = Some([12., 9.]);
        for id in [17, 3] {
            assert!(matches!(
                touches.translate(0, id, pt),
                Ok(Some(Input::Down { .. }))
            ));
        }
        assert!(matches!(
            touches.translate(1, 3, pt),
            Ok(Some(Input::Move { id: 3, .. }))
        ));
        assert!(matches!(
            touches.translate(2, 3, None),
            Ok(Some(Input::CancelTouches))
        ));
        for (action, id) in [(0, 4), (2, 17), (1, 4), (2, 4)] {
            assert!(touches.translate(action, id, pt).unwrap().is_none());
        }
        assert!(matches!(
            touches.translate(0, 4, pt),
            Ok(Some(Input::Down { .. }))
        ));
        assert!(matches!(
            touches.translate(3, 0, None),
            Ok(Some(Input::CancelTouches))
        ));
        assert!(touches.translate(1, 4, pt).unwrap().is_none());
        assert!(touches.translate(2, 4, pt).unwrap().is_none());
        assert!(matches!(
            touches.translate(0, 4, pt),
            Ok(Some(Input::Down { .. }))
        ));
    }

    #[test]
    fn cancelled_touch_cannot_hover_or_click_a_real_lua_button() {
        use crate::{host::HostOptions, session::Session};
        use selenis_content::{PackagedGame, Resources, SaveStore};
        use std::sync::Arc;

        let files = Resources::from_memory([
            (
                "system.ini",
                b"[ANDROID]\nBOOT=main.iet\nWIDTH=480\nHEIGHT=320\n".as_slice(),
            ),
            ("main.iet", b"[stop]".as_slice()),
        ])
        .unwrap();
        let game = PackagedGame::from_resources(Arc::new(files), "ANDROID").unwrap();
        let mut session = Session::start(
            game,
            Some(Arc::new(SaveStore::memory())),
            HostOptions {
                pc_touch: true,
                ..HostOptions::default()
            },
            "android",
        )
        .unwrap();
        session.step(1).unwrap();
        session.runtime.run_lua("button", br#"
            over=0 out=0 clicks=0
            function enter() over=over+1 end
            function leave() out=out+1 end
            function click() clicks=clicks+1 end
            engine:tag{"lyc",id="2",width=64,height=32,color="eeeeee"}
            for event,fn in pairs{rollover="enter",rollout="leave",click="click"} do
                engine:tag{"lyevent",id="2",type=event,mode="init",handler="calllua",["function"]=fn}
            end
            engine:tag("flip")
        "#).unwrap();
        let view = Viewport::new([session.width, session.height], [2400, 1080], false).unwrap();
        let mut touches = TouchSequence::default();
        let mut play = |s: &mut Session, path: &[(i32, i32, f32)]| {
            for &(action, id, x) in path {
                if let Some(input) = touches.translate(action, id, view.map(x, 27.)).unwrap() {
                    s.input(input).unwrap();
                }
                s.step(17).unwrap();
            }
            s.step(17).unwrap();
        };
        session
            .input(Input::Key {
                code: 17,
                down: true,
            })
            .unwrap();
        session.step(16).unwrap();
        play(&mut session, &[(0, 0, 60.), (1, 0, 450.), (2, 0, 450.)]);
        play(&mut session, &[(0, 0, 1300.), (3, 0, 0.)]);
        play(
            &mut session,
            &[(0, 0, 1300.), (1, 0, 55.), (1, 0, 450.), (2, 0, 450.)],
        );
        play(
            &mut session,
            &[
                (0, 0, 1300.),
                (0, 1, 55.),
                (2, 1, 55.),
                (1, 0, 450.),
                (2, 0, 450.),
            ],
        );
        session
            .runtime
            .run_lua(
                "cancelled",
                b"assert(over==0 and clicks==0 and engine:getMousePoint().x==-1)",
            )
            .unwrap();
        session.runtime.run_lua(
            "held", b"assert(engine:isDown(17) and not engine:isDown(138) and engine:getTouchCount()==0)",
        ).unwrap();
        session.input(Input::Focus(false)).unwrap();
        session.step(16).unwrap();
        session
            .runtime
            .run_lua("blur", b"assert(not engine:isDown(17))")
            .unwrap();
        session.input(Input::Focus(true)).unwrap();
        session.step(16).unwrap();
        play(&mut session, &[(0, 0, 450.), (2, 0, 450.)]);
        session
            .runtime
            .run_lua(
                "next_tap",
                b"assert(over==1 and out==1 and clicks==1 and engine:getMousePoint().x==-1)",
            )
            .unwrap();
    }
}
