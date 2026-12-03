// SPDX-License-Identifier: GPL-2.0-only

//! C ABI bridge for IEEE 802.3ah and China Telecom CTC 2.1/3.0 OAM sessions.

use std::slice;

use crate::oam::{
    build as build_oampdu, CtcSession, IeeeSession, OamConfig, OamPdu, CODE_EVENT_NOTIFICATION,
    CODE_INFORMATION, CODE_LOOPBACK_CONTROL, CODE_ORGANIZATION_SPECIFIC, FLAGS_STABLE,
};
use crate::{identity_to_config, Identity};

#[repr(C)]
pub struct OamStatus {
    pub enabled: u8,
    pub ctc_enabled: u8,
    pub ctc_version: u8,
    pub discovery_state: u8,
    pub auth_state: u8,
    pub auth_failure: u8,
    pub vlan_mode: u8,
    pub reserved: u8,
    pub rx_frames: u64,
    pub tx_frames: u64,
    pub info_rx: u64,
    pub event_rx: u64,
    pub ctc_get_rx: u64,
    pub ctc_set_rx: u64,
    pub ctc_unsupported: u64,
}

pub struct OamAgent {
    enabled: bool,
    config: OamConfig,
    source_mac: [u8; 6],
    ieee: IeeeSession,
    ctc: CtcSession,
    rx_frames: u64,
    tx_frames: u64,
}

impl OamAgent {
    fn from_identity(identity: &Identity) -> Self {
        let cfg = identity_to_config(identity);
        let enabled = identity.oam_operator != 0;
        let mut config = OamConfig::from_identity(&cfg);
        config.operator = match identity.oam_operator {
            2 => "ctc".to_owned(),
            _ => "ieee".to_owned(),
        };
        if identity.ctc_version == 0x21 {
            config.ctc_versions = vec![0x21];
        } else if identity.ctc_version == 0x30 {
            config.ctc_versions = vec![0x21, 0x30];
        }
        let source_mac = if identity.mac_address == [0; 6] {
            [0xd0, 0x45, 0x8d, 0x84, 0x09, 0x00]
        } else {
            identity.mac_address
        };
        Self {
            enabled,
            config,
            source_mac,
            ieee: IeeeSession::new(),
            ctc: CtcSession::new(),
            rx_frames: 0,
            tx_frames: 0,
        }
    }

    fn reset(&mut self) {
        self.ieee = IeeeSession::new();
        self.ctc = CtcSession::new();
        self.rx_frames = 0;
        self.tx_frames = 0;
    }

    fn dispatch(&mut self, rx: &[u8]) -> Result<Option<Vec<u8>>, i32> {
        if !self.enabled {
            return Ok(None);
        }
        let pdu = OamPdu::parse(rx).map_err(|_| -74)?;
        self.rx_frames += 1;

        match pdu.code {
            CODE_INFORMATION => {
                let payload = self
                    .ieee
                    .handle_information(pdu.payload, self.source_mac, &self.config, &mut self.ctc)
                    .map_err(|_| -74)?;
                let frame = build_oampdu(self.source_mac, FLAGS_STABLE, CODE_INFORMATION, &payload);
                self.tx_frames += 1;
                Ok(Some(frame))
            }
            CODE_EVENT_NOTIFICATION => {
                self.ieee.event_rx += 1;
                Ok(None)
            }
            CODE_ORGANIZATION_SPECIFIC => {
                if !self.config.ctc_enabled() {
                    return Ok(None);
                }
                let outcome = self
                    .ctc
                    .handle_organization_pdu(pdu.payload, &self.config, self.source_mac)
                    .map_err(|_| -74)?;
                if let Some(resp) = outcome.response {
                    let frame = build_oampdu(
                        self.source_mac,
                        FLAGS_STABLE,
                        CODE_ORGANIZATION_SPECIFIC,
                        &resp,
                    );
                    self.tx_frames += 1;
                    Ok(Some(frame))
                } else {
                    Ok(None)
                }
            }
            CODE_LOOPBACK_CONTROL => Ok(None),
            _ => Ok(None),
        }
    }

    fn tick(&mut self) -> Option<Vec<u8>> {
        if !self.enabled {
            return None;
        }
        // Periodic 1 Hz IEEE 802.3ah Local Information TLV + End TLV keepalive.
        let mut payload = Vec::with_capacity(17);
        payload.push(0x01); // INFO_LOCAL
        payload.push(16);
        payload.push(0x01); // OAM version 1
        payload.extend_from_slice(&1u16.to_be_bytes());
        payload.push(0x00); // state
        payload.push(0x08); // passive + Link Event support
        payload.extend_from_slice(&1500u16.to_be_bytes());
        payload.extend_from_slice(&self.source_mac[..3]);
        payload.extend_from_slice(&[0; 4]);
        payload.push(0x00); // INFO_END

        let frame = build_oampdu(self.source_mac, FLAGS_STABLE, CODE_INFORMATION, &payload);
        self.tx_frames += 1;
        Some(frame)
    }

    fn status(&self) -> OamStatus {
        let snap = self.ctc.snapshot();
        let discovery_state = match snap.discovery_state {
            "version-offered" => 1,
            "operational" => 2,
            _ => 0,
        };
        let auth_state = match snap.authentication {
            "pending" => 1,
            "accepted" => 2,
            "rejected" => 3,
            _ => 0,
        };
        OamStatus {
            enabled: u8::from(self.enabled),
            ctc_enabled: u8::from(self.enabled && self.config.ctc_enabled()),
            ctc_version: snap.selected_version.unwrap_or(0),
            discovery_state,
            auth_state,
            auth_failure: snap.authentication_failure.unwrap_or(0),
            vlan_mode: snap.vlan_mode.unwrap_or(0xff),
            reserved: 0,
            rx_frames: self.rx_frames,
            tx_frames: self.tx_frames,
            info_rx: self.ieee.information_rx,
            event_rx: self.ieee.event_rx,
            ctc_get_rx: snap.get_requests,
            ctc_set_rx: snap.set_requests,
            ctc_unsupported: snap.unsupported_requests,
        }
    }
}

#[no_mangle]
pub unsafe extern "C" fn zxpon_oam_new(identity: *const Identity) -> *mut OamAgent {
    if identity.is_null() {
        return std::ptr::null_mut();
    }
    Box::into_raw(Box::new(OamAgent::from_identity(&*identity)))
}

#[no_mangle]
pub unsafe extern "C" fn zxpon_oam_free(agent: *mut OamAgent) {
    if !agent.is_null() {
        drop(Box::from_raw(agent));
    }
}

#[no_mangle]
pub unsafe extern "C" fn zxpon_oam_reset(agent: *mut OamAgent) {
    if let Some(agent) = agent.as_mut() {
        agent.reset();
    }
}

#[no_mangle]
pub unsafe extern "C" fn zxpon_oam_dispatch(
    agent: *mut OamAgent,
    rx: *const u8,
    rx_len: usize,
    tx: *mut u8,
    tx_cap: usize,
) -> i32 {
    let Some(agent) = agent.as_mut() else {
        return -22;
    };
    if rx.is_null() && rx_len > 0 {
        return -22;
    }
    let rx_slice = if rx_len == 0 {
        &[]
    } else {
        slice::from_raw_parts(rx, rx_len)
    };
    match agent.dispatch(rx_slice) {
        Ok(Some(frame)) => {
            if tx.is_null() || tx_cap < frame.len() {
                return -28;
            }
            std::ptr::copy_nonoverlapping(frame.as_ptr(), tx, frame.len());
            frame.len() as i32
        }
        Ok(None) => 0,
        Err(code) => code,
    }
}

#[no_mangle]
pub unsafe extern "C" fn zxpon_oam_tick(
    agent: *mut OamAgent,
    tx: *mut u8,
    tx_cap: usize,
) -> i32 {
    let Some(agent) = agent.as_mut() else {
        return -22;
    };
    match agent.tick() {
        Some(frame) => {
            if tx.is_null() || tx_cap < frame.len() {
                return -28;
            }
            std::ptr::copy_nonoverlapping(frame.as_ptr(), tx, frame.len());
            frame.len() as i32
        }
        None => 0,
    }
}

#[no_mangle]
pub unsafe extern "C" fn zxpon_oam_status(agent: *const OamAgent, out: *mut OamStatus) {
    if out.is_null() {
        return;
    }
    if let Some(agent) = agent.as_ref() {
        *out = agent.status();
    } else {
        *out = OamStatus {
            enabled: 0,
            ctc_enabled: 0,
            ctc_version: 0,
            discovery_state: 0,
            auth_state: 0,
            auth_failure: 0,
            vlan_mode: 0xff,
            reserved: 0,
            rx_frames: 0,
            tx_frames: 0,
            info_rx: 0,
            event_rx: 0,
            ctc_get_rx: 0,
            ctc_set_rx: 0,
            ctc_unsupported: 0,
        };
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::oam::SLOW_PROTOCOLS_MULTICAST;

    fn sample_identity(oam_operator: u8, ctc_version: u8) -> Identity {
        let mut id = Identity {
            serial: *b"HWTC1234",
            equipment: [0; 20],
            hardware: [0; 14],
            software: [0; 14],
            loid: [0; 24],
            password: [0; 12],
            operator: *b"CTC\0",
            psk: [0; 16],
            has_psk: 0,
            omcc_version: 0xb0,
            disable_enhanced_security: 0,
            pon_mode: 5, // 10gepon_asym
            gpon_password: [0; 10],
            mac_address: [0xd0, 0x45, 0x8d, 0x84, 0x09, 0x00],
            oam_operator,
            ctc_version,
        };
        id.equipment[..8].copy_from_slice(b"SK-D840N");
        id.loid[..9].copy_from_slice(b"TESTLOID1");
        id.password[..6].copy_from_slice(b"SECRET");
        id
    }

    fn local_info_tlv(mac: [u8; 6]) -> Vec<u8> {
        let mut tlv = vec![0x01, 16, 0x01, 0x00, 0x01, 0x00, 0x09, 0x05, 0xdc];
        tlv.extend_from_slice(&mac[..3]);
        tlv.extend_from_slice(&[0; 4]);
        tlv
    }

    #[test]
    fn ieee_and_ctc_full_discovery_auth_and_get_sn() {
        let id = sample_identity(2, 0x30);
        unsafe {
            let agent = zxpon_oam_new(&id);
            assert!(!agent.is_null());

            let olt_mac = [0x00, 0x11, 0x22, 0x33, 0x44, 0x55];
            let mut tx = [0u8; 1518];

            // 1. OLT sends Information PDU with Local TLV + CTC version offer (0x21, 0x30)
            let mut info_offer = local_info_tlv(olt_mac);
            info_offer.extend_from_slice(&[
                0xfe, 15, 0x11, 0x11, 0x11, 0x01, 0x00,
                0x11, 0x11, 0x11, 0x21,
                0x11, 0x11, 0x11, 0x30,
                0x00,
            ]);
            let offer_frame = build_oampdu(olt_mac, FLAGS_STABLE, CODE_INFORMATION, &info_offer);
            let n = zxpon_oam_dispatch(agent, offer_frame.as_ptr(), offer_frame.len(), tx.as_mut_ptr(), tx.len());
            assert!(n >= 60);
            assert_eq!(&tx[..6], &SLOW_PROTOCOLS_MULTICAST);
            assert_eq!(&tx[12..15], &[0x88, 0x09, 0x03]);

            let mut st = std::mem::zeroed::<OamStatus>();
            zxpon_oam_status(agent, &mut st);
            assert_eq!(st.enabled, 1);
            assert_eq!(st.ctc_enabled, 1);
            assert_eq!(st.discovery_state, 1); // Offered

            // 2. OLT selects CTC 0x30
            let mut info_sel = local_info_tlv(olt_mac);
            info_sel.extend_from_slice(&[0xfe, 7, 0x11, 0x11, 0x11, 0x01, 0x30, 0x00]);
            let sel_frame = build_oampdu(olt_mac, FLAGS_STABLE, CODE_INFORMATION, &info_sel);
            let n = zxpon_oam_dispatch(agent, sel_frame.as_ptr(), sel_frame.len(), tx.as_mut_ptr(), tx.len());
            assert!(n >= 60);

            zxpon_oam_status(agent, &mut st);
            assert_eq!(st.discovery_state, 2); // Operational
            assert_eq!(st.ctc_version, 0x30);

            // 3. OLT sends CTC Authentication Request (LOID/Password)
            let auth_req = [0x11, 0x11, 0x11, 0x05, 0x01, 0x00, 0x01, 0x01];
            let auth_frame = build_oampdu(olt_mac, FLAGS_STABLE, CODE_ORGANIZATION_SPECIFIC, &auth_req);
            let n = zxpon_oam_dispatch(agent, auth_frame.as_ptr(), auth_frame.len(), tx.as_mut_ptr(), tx.len());
            assert!(n >= 60);
            let pdu = OamPdu::parse(&tx[..n as usize]).unwrap();
            assert_eq!(pdu.code, CODE_ORGANIZATION_SPECIFIC);
            assert_eq!(&pdu.payload[..5], &[0x11, 0x11, 0x11, 0x05, 0x02]); // AUTH_RESPONSE
            assert_eq!(&pdu.payload[8 + 24 - 9..8 + 24], b"TESTLOID1");

            // 4. OLT sends CTC Authentication Success
            let auth_ok = [0x11, 0x11, 0x11, 0x05, 0x03, 0x00, 0x00];
            let ok_frame = build_oampdu(olt_mac, FLAGS_STABLE, CODE_ORGANIZATION_SPECIFIC, &auth_ok);
            let n = zxpon_oam_dispatch(agent, ok_frame.as_ptr(), ok_frame.len(), tx.as_mut_ptr(), tx.len());
            assert_eq!(n, 0);

            zxpon_oam_status(agent, &mut st);
            assert_eq!(st.auth_state, 2); // Authenticated

            // 5. OLT sends CTC Get ONU SN (branch 0xc7, leaf 0x0001)
            let get_sn = [0x11, 0x11, 0x11, 0x01, 0xc7, 0x00, 0x01, 0x00];
            let get_frame = build_oampdu(olt_mac, FLAGS_STABLE, CODE_ORGANIZATION_SPECIFIC, &get_sn);
            let n = zxpon_oam_dispatch(agent, get_frame.as_ptr(), get_frame.len(), tx.as_mut_ptr(), tx.len());
            assert!(n >= 60);
            let sn_pdu = OamPdu::parse(&tx[..n as usize]).unwrap();
            assert_eq!(sn_pdu.code, CODE_ORGANIZATION_SPECIFIC);
            // OUI(3) + ExtOpcode(0x02) + branch(0xc7) + leaf(0x0001) + width(54 for CTC 3.0) + value(54)
            assert_eq!(&sn_pdu.payload[..8], &[0x11, 0x11, 0x11, 0x02, 0xc7, 0x00, 0x01, 54]);
            assert_eq!(&sn_pdu.payload[8..12], b"HWTC");
            assert_eq!(&sn_pdu.payload[8 + 38..8 + 46], b"SK-D840N");
            zxpon_oam_status(agent, &mut st);
            assert_eq!(st.ctc_get_rx, 1);

            // 6. Periodic tick generates valid 60B Information OAMPDU
            let tn = zxpon_oam_tick(agent, tx.as_mut_ptr(), tx.len());
            assert_eq!(tn, 60);
            assert_eq!(OamPdu::parse(&tx[..tn as usize]).unwrap().code, CODE_INFORMATION);

            // 7. Reset clears state
            zxpon_oam_reset(agent);
            zxpon_oam_status(agent, &mut st);
            assert_eq!(st.discovery_state, 0);
            assert_eq!(st.auth_state, 0);
            assert_eq!(st.rx_frames, 0);

            zxpon_oam_free(agent);
        }
    }

    #[test]
    fn disabled_oam_returns_zero_frames() {
        let id = sample_identity(0, 0);
        unsafe {
            let agent = zxpon_oam_new(&id);
            let mut tx = [0u8; 128];
            assert_eq!(zxpon_oam_tick(agent, tx.as_mut_ptr(), tx.len()), 0);
            let mut st = std::mem::zeroed::<OamStatus>();
            zxpon_oam_status(agent, &mut st);
            assert_eq!(st.enabled, 0);
            assert_eq!(st.ctc_enabled, 0);
            zxpon_oam_free(agent);
        }
    }
}
