package cheevo

import (
	"bytes"
	"encoding/binary"
	"fmt"
	"math"
	"sort"
)

// Attribution & Credit:
// Valve Binary KeyValues (VDF) encoder implementation for Steam achievement schemas.
// Based on the format utilized by niwia in SLS-AH (SLSsteam Achievement Helper):
// https://github.com/niwia/SLSah (LGPL-3.0)

const (
	TypeNone     byte = 0x00
	TypeString   byte = 0x01
	TypeInt32    byte = 0x02
	TypeFloat32  byte = 0x03
	TypePointer  byte = 0x04
	TypeWideStr  byte = 0x05
	TypeColor    byte = 0x06
	TypeUInt64   byte = 0x07
	TypeEnd      byte = 0x08
)

// InitialUserStatsStub is the standard 38-byte initial binary VDF user stat cache.
// Represents: {"cache": {"crc": 0, "PendingChanges": 0}}
var InitialUserStatsStub = []byte{
	0x00, 'c', 'a', 'c', 'h', 'e', 0x00,
	0x02, 'c', 'r', 'c', 0x00, 0x00, 0x00, 0x00, 0x00,
	0x02, 'P', 'e', 'n', 'd', 'i', 'n', 'g', 'C', 'h', 'a', 'n', 'g', 'e', 's', 0x00, 0x00, 0x00, 0x00, 0x00,
	0x08, 0x08,
}

// EncodeBinaryVDF encodes a map structure into Valve's binary KeyValues format.
func EncodeBinaryVDF(data map[string]interface{}) ([]byte, error) {
	var buf bytes.Buffer
	if err := encodeTable(&buf, data); err != nil {
		return nil, err
	}
	return buf.Bytes(), nil
}

func encodeTable(buf *bytes.Buffer, table map[string]interface{}) error {
	keys := make([]string, 0, len(table))
	for k := range table {
		keys = append(keys, k)
	}
	sort.Strings(keys)

	for _, k := range keys {
		val := table[k]
		if err := encodeKeyValue(buf, k, val); err != nil {
			return err
		}
	}
	buf.WriteByte(TypeEnd)
	return nil
}

func encodeKeyValue(buf *bytes.Buffer, key string, val interface{}) error {
	switch v := val.(type) {
	case map[string]interface{}:
		buf.WriteByte(TypeNone)
		buf.WriteString(key)
		buf.WriteByte(0x00)
		return encodeTable(buf, v)

	case string:
		buf.WriteByte(TypeString)
		buf.WriteString(key)
		buf.WriteByte(0x00)
		buf.WriteString(v)
		buf.WriteByte(0x00)

	case int:
		buf.WriteByte(TypeInt32)
		buf.WriteString(key)
		buf.WriteByte(0x00)
		var b [4]byte
		binary.LittleEndian.PutUint32(b[:], uint32(int32(v)))
		buf.Write(b[:])

	case int32:
		buf.WriteByte(TypeInt32)
		buf.WriteString(key)
		buf.WriteByte(0x00)
		var b [4]byte
		binary.LittleEndian.PutUint32(b[:], uint32(v))
		buf.Write(b[:])

	case int64:
		buf.WriteByte(TypeUInt64)
		buf.WriteString(key)
		buf.WriteByte(0x00)
		var b [8]byte
		binary.LittleEndian.PutUint64(b[:], uint64(v))
		buf.Write(b[:])

	case uint64:
		buf.WriteByte(TypeUInt64)
		buf.WriteString(key)
		buf.WriteByte(0x00)
		var b [8]byte
		binary.LittleEndian.PutUint64(b[:], v)
		buf.Write(b[:])

	case float32:
		buf.WriteByte(TypeFloat32)
		buf.WriteString(key)
		buf.WriteByte(0x00)
		var b [4]byte
		binary.LittleEndian.PutUint32(b[:], math.Float32bits(v))
		buf.Write(b[:])

	case float64:
		buf.WriteByte(TypeFloat32)
		buf.WriteString(key)
		buf.WriteByte(0x00)
		var b [4]byte
		binary.LittleEndian.PutUint32(b[:], math.Float32bits(float32(v)))
		buf.Write(b[:])

	default:
		return fmt.Errorf("unsupported VDF type for key %q: %T", key, val)
	}
	return nil
}
