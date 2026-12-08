// SPDX-License-Identifier: GPL-2.0-only

use super::config::OamConfig;
use super::ctc::CtcSession;
use super::frame::{
    FLAGS_LOCAL_EVAL, FLAGS_LOCAL_STABLE, FLAGS_REMOTE_EVAL, FLAGS_REMOTE_STABLE, FLAGS_STABLE,
};

const INFO_END: u8 = 0x00;
const INFO_LOCAL: u8 = 0x01;
const INFO_REMOTE: u8 = 0x02;
const INFO_ORGANIZATION_SPECIFIC: u8 = 0xfe;
const INFO_LENGTH: usize = 16;
const STATE_FWD: u8 = 0x00;
const STATE_EVAL_DISCARD: u8 = 0x06;

#[derive(Debug)]
pub struct InfoOutcome {
    pub tx_flags: u16,
    pub payload: Vec<u8>,
    pub discovery_restarted: bool,
}

pub struct IeeeSession {
    revision: u16,
    remote_stable: bool,
    peer_local: Option<[u8; INFO_LENGTH]>,
    pub information_rx: u64,
    pub event_rx: u64,
}

impl IeeeSession {
    pub fn new() -> Self {
        Self {
            revision: 1,
            remote_stable: false,
            peer_local: None,
            information_rx: 0,
            event_rx: 0,
        }
    }

    pub fn handle_information(
        &mut self,
        rx_flags: u16,
        payload: &[u8],
        source_mac: [u8; 6],
        config: &OamConfig,
        ctc: &mut CtcSession,
    ) -> Result<InfoOutcome, &'static str> {
        self.information_rx += 1;
        let mut offset = 0;
        let mut remote_information: Option<[u8; INFO_LENGTH]> = None;
        let mut org_tlvs: Vec<&[u8]> = Vec::new();

        while offset < payload.len() {
            let info_type = payload[offset];
            if info_type == INFO_END {
                break;
            }
            if offset + 2 > payload.len() {
                return Err("information TLV header is truncated");
            }
            let length = payload[offset + 1] as usize;
            if length < 2 || offset + length > payload.len() {
                return Err("information TLV has an invalid length");
            }
            let tlv = &payload[offset..offset + length];

            match info_type {
                INFO_LOCAL if length == INFO_LENGTH => {
                    let mut peer = [0u8; INFO_LENGTH];
                    peer.copy_from_slice(tlv);
                    remote_information = Some(peer);
                }
                INFO_ORGANIZATION_SPECIFIC if config.ctc_enabled() => {
                    org_tlvs.push(tlv);
                }
                _ => {}
            }
            offset += length;
        }

        let remote_information =
            remote_information.ok_or("information PDU does not contain Local Information")?;
        self.peer_local = Some(remote_information);

        // IEEE 802.3ah Clause 57.3.2.1 discovery handshake:
        // When the OLT is still evaluating (Local Stable bit clear), mirror its
        // evaluating state without advertising Remote Stable or CTC extensions.
        if (rx_flags & FLAGS_LOCAL_STABLE) == 0 {
            let remote_bits = if (rx_flags & FLAGS_LOCAL_EVAL) != 0 {
                FLAGS_REMOTE_EVAL
            } else {
                0
            };
            let local_bits = if (rx_flags & (FLAGS_REMOTE_EVAL | FLAGS_REMOTE_STABLE)) != 0 {
                FLAGS_LOCAL_STABLE
            } else {
                FLAGS_LOCAL_EVAL
            };
            let tx_flags = local_bits | remote_bits;
            let state = if (tx_flags & FLAGS_LOCAL_STABLE) != 0 {
                STATE_FWD
            } else {
                STATE_EVAL_DISCARD
            };
            let mut discovery_restarted = false;
            if self.remote_stable {
                self.remote_stable = false;
                ctc.reset();
                discovery_restarted = true;
            }
            self.revision = self.revision.wrapping_add(1);

            let mut response = local_information(self.revision, state, source_mac);
            response.push(INFO_REMOTE);
            response.extend_from_slice(&remote_information[1..]);
            response.push(INFO_END);
            return Ok(InfoOutcome {
                tx_flags,
                payload: response,
                discovery_restarted,
            });
        }

        let mut revision_bump = !self.remote_stable;
        self.remote_stable = true;

        let prev_ctc = {
            let snap = ctc.snapshot();
            (snap.discovery_state, snap.selected_version)
        };
        let mut ctc_response = None;
        for tlv in org_tlvs {
            if let Some(resp) = ctc.handle_information_tlv(tlv, config)? {
                ctc_response = Some(resp);
            }
        }
        let next_ctc = {
            let snap = ctc.snapshot();
            (snap.discovery_state, snap.selected_version)
        };
        if next_ctc != prev_ctc {
            revision_bump = true;
        }
        if revision_bump {
            self.revision = self.revision.wrapping_add(1);
        }

        let mut response = local_information(self.revision, STATE_FWD, source_mac);
        response.push(INFO_REMOTE);
        response.extend_from_slice(&remote_information[1..]);
        if let Some(ctc_response) = ctc_response {
            response.extend_from_slice(&ctc_response);
        }
        response.push(INFO_END);
        Ok(InfoOutcome {
            tx_flags: FLAGS_STABLE,
            payload: response,
            discovery_restarted: false,
        })
    }

    pub fn build_keepalive(&self, source_mac: [u8; 6]) -> Option<Vec<u8>> {
        if !self.remote_stable {
            return None;
        }
        let peer_local = self.peer_local?;
        let mut payload = Vec::with_capacity(INFO_LENGTH * 2 + 1);
        payload.extend_from_slice(&local_information(self.revision, STATE_FWD, source_mac));
        payload.push(INFO_REMOTE);
        payload.extend_from_slice(&peer_local[1..]);
        payload.push(INFO_END);
        Some(payload)
    }
}

fn local_information(revision: u16, state: u8, source_mac: [u8; 6]) -> Vec<u8> {
    let mut information = Vec::with_capacity(INFO_LENGTH);
    information.push(INFO_LOCAL);
    information.push(INFO_LENGTH as u8);
    information.push(1);
    information.extend_from_slice(&revision.to_be_bytes());
    information.push(state);
    // Passive mode advertises Link Event support.
    information.push(0x08);
    information.extend_from_slice(&1500u16.to_be_bytes());
    information.extend_from_slice(&source_mac[..3]);
    information.extend_from_slice(&[0; 4]);
    information
}
