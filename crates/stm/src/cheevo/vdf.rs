// Attribution & Credit:
// Valve Binary KeyValues (VDF) encoder implementation for Steam achievement schemas.
// Based on the format utilized by niwia in SLS-AH (SLSsteam Achievement Helper):
// https://github.com/niwia/SLSah (LGPL-3.0)

use std::collections::BTreeMap;

pub const TYPE_NONE: u8 = 0x00;
pub const TYPE_STRING: u8 = 0x01;
pub const TYPE_INT32: u8 = 0x02;
pub const TYPE_FLOAT32: u8 = 0x03;
#[allow(dead_code)]
pub const TYPE_POINTER: u8 = 0x04;
#[allow(dead_code)]
pub const TYPE_WIDE_STR: u8 = 0x05;
#[allow(dead_code)]
pub const TYPE_COLOR: u8 = 0x06;
pub const TYPE_UINT64: u8 = 0x07;
pub const TYPE_END: u8 = 0x08;

/// Standard 38-byte initial binary VDF user stat cache:
/// `{"cache": {"crc": 0, "PendingChanges": 0}}`
pub const INITIAL_USER_STATS_STUB: &[u8] = &[
    0x00, b'c', b'a', b'c', b'h', b'e', 0x00,
    0x02, b'c', b'r', b'c', 0x00, 0x00, 0x00, 0x00, 0x00,
    0x02, b'P', b'e', b'n', b'd', b'i', b'n', b'g', b'C', b'h', b'a', b'n', b'g', b'e', b's', 0x00,
    0x00, 0x00, 0x00, 0x00,
    0x08, 0x08,
];

#[derive(Debug, Clone, PartialEq)]
#[allow(dead_code)]
pub enum VdfValue {
    Table(BTreeMap<String, VdfValue>),
    String(String),
    Int32(i32),
    UInt64(u64),
    Float32(f32),
}

pub fn encode_binary_vdf(data: &BTreeMap<String, VdfValue>) -> Vec<u8> {
    let mut buf = Vec::new();
    encode_table(&mut buf, data);
    buf
}

fn encode_table(buf: &mut Vec<u8>, table: &BTreeMap<String, VdfValue>) {
    for (k, v) in table {
        encode_key_value(buf, k, v);
    }
    buf.push(TYPE_END);
}

fn encode_key_value(buf: &mut Vec<u8>, key: &str, val: &VdfValue) {
    match val {
        VdfValue::Table(sub) => {
            buf.push(TYPE_NONE);
            buf.extend_from_slice(key.as_bytes());
            buf.push(0x00);
            encode_table(buf, sub);
        }
        VdfValue::String(s) => {
            buf.push(TYPE_STRING);
            buf.extend_from_slice(key.as_bytes());
            buf.push(0x00);
            buf.extend_from_slice(s.as_bytes());
            buf.push(0x00);
        }
        VdfValue::Int32(n) => {
            buf.push(TYPE_INT32);
            buf.extend_from_slice(key.as_bytes());
            buf.push(0x00);
            buf.extend_from_slice(&n.to_le_bytes());
        }
        VdfValue::UInt64(n) => {
            buf.push(TYPE_UINT64);
            buf.extend_from_slice(key.as_bytes());
            buf.push(0x00);
            buf.extend_from_slice(&n.to_le_bytes());
        }
        VdfValue::Float32(f) => {
            buf.push(TYPE_FLOAT32);
            buf.extend_from_slice(key.as_bytes());
            buf.push(0x00);
            buf.extend_from_slice(&f.to_bits().to_le_bytes());
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn initial_stub_is_38_bytes() {
        assert_eq!(INITIAL_USER_STATS_STUB.len(), 38);
    }

    #[test]
    fn encode_binary_vdf_deterministic_and_valid() {
        let mut inner = BTreeMap::new();
        inner.insert("PendingChanges".into(), VdfValue::Int32(0));
        inner.insert("crc".into(), VdfValue::Int32(0));
        let mut root = BTreeMap::new();
        root.insert("cache".into(), VdfValue::Table(inner));

        let encoded = encode_binary_vdf(&root);
        assert_eq!(encoded[0], TYPE_NONE);
        assert_eq!(*encoded.last().unwrap(), TYPE_END);
        assert_eq!(encoded.len(), 38);
    }
}
