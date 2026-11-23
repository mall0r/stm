//! Pure-Rust cjson-compatible Lua module built on serde_json.
//!
//! Matches lua-cjson semantics used by Lumen:
//!   - cjson.encode(val) -> string
//!   - cjson.decode(str) -> value (raises on malformed input)
//!   - cjson.null        -> mlua::Value::NULL (lightuserdata sentinel)
//!   - cjson.array_mt / cjson.empty_array_mt -> forces empty Lua tables to encode as `[]`

use mlua::prelude::*;
use serde_json::{Map, Number, Value as JsonValue};

const ARRAY_MT_KEY: &str = "__lumen_cjson_array_mt";

fn is_array_mt(lua: &Lua, tbl: &LuaTable) -> bool {
    let Some(mt) = tbl.metatable() else {
        return false;
    };
    let Ok(expected) = lua.named_registry_value::<LuaTable>(ARRAY_MT_KEY) else {
        return false;
    };
    mt == expected
}

fn lua_to_json(lua: &Lua, val: LuaValue, depth: usize) -> LuaResult<JsonValue> {
    if depth > 128 {
        return Err(LuaError::RuntimeError(
            "Cannot serialise, excessive nesting".into(),
        ));
    }
    match val {
        LuaValue::Nil => Ok(JsonValue::Null),
        LuaValue::LightUserData(p) if p.0.is_null() => Ok(JsonValue::Null),
        LuaValue::Boolean(b) => Ok(JsonValue::Bool(b)),
        LuaValue::Integer(i) => Ok(JsonValue::Number(Number::from(i))),
        LuaValue::Number(n) => {
            if !n.is_finite() {
                return Err(LuaError::RuntimeError(
                    "Cannot serialise number: must not be NaN or Infinity".into(),
                ));
            }
            if n.fract() == 0.0 && n >= (i64::MIN as f64) && n <= (i64::MAX as f64) {
                let i = n as i64;
                if (i as f64) == n {
                    return Ok(JsonValue::Number(Number::from(i)));
                }
            }
            let num = Number::from_f64(n).ok_or_else(|| {
                LuaError::RuntimeError("Cannot serialise number".into())
            })?;
            Ok(JsonValue::Number(num))
        }
        LuaValue::String(s) => Ok(JsonValue::String(s.to_string_lossy())),
        LuaValue::Table(t) => {
            let mut count = 0usize;
            let mut max_idx = 0usize;
            let mut all_pos_int = true;

            for pair in t.clone().pairs::<LuaValue, LuaValue>() {
                let (k, _) = pair?;
                count += 1;
                match k {
                    LuaValue::Integer(i) if i >= 1 => {
                        let u = i as usize;
                        if u > max_idx {
                            max_idx = u;
                        }
                    }
                    LuaValue::Number(n) if n >= 1.0 && n.fract() == 0.0 => {
                        let u = n as usize;
                        if u > max_idx {
                            max_idx = u;
                        }
                    }
                    _ => {
                        all_pos_int = false;
                    }
                }
            }

            if count == 0 {
                if is_array_mt(lua, &t) {
                    return Ok(JsonValue::Array(Vec::new()));
                }
                return Ok(JsonValue::Object(Map::new()));
            }

            // Dense 1..=count array (or explicit array_mt with numeric keys)
            if all_pos_int && (max_idx == count || (is_array_mt(lua, &t) && max_idx <= count + 10)) {
                let mut arr = Vec::with_capacity(max_idx);
                for idx in 1..=max_idx {
                    let elem: LuaValue = t.raw_get(idx)?;
                    arr.push(lua_to_json(lua, elem, depth + 1)?);
                }
                return Ok(JsonValue::Array(arr));
            }

            let mut map = Map::with_capacity(count);
            for pair in t.pairs::<LuaValue, LuaValue>() {
                let (k, v) = pair?;
                let key = match k {
                    LuaValue::String(s) => s.to_string_lossy(),
                    LuaValue::Integer(i) => i.to_string(),
                    LuaValue::Number(n) => n.to_string(),
                    _ => {
                        return Err(LuaError::RuntimeError(
                            "Cannot serialise table key".into(),
                        ));
                    }
                };
                map.insert(key, lua_to_json(lua, v, depth + 1)?);
            }
            Ok(JsonValue::Object(map))
        }
        other => Err(LuaError::RuntimeError(format!(
            "Cannot serialise {}: type not supported",
            other.type_name()
        ))),
    }
}

fn json_to_lua(lua: &Lua, val: JsonValue) -> LuaResult<LuaValue> {
    match val {
        JsonValue::Null => Ok(LuaValue::NULL),
        JsonValue::Bool(b) => Ok(LuaValue::Boolean(b)),
        JsonValue::Number(n) => {
            if let Some(i) = n.as_i64() {
                Ok(LuaValue::Integer(i))
            } else if let Some(u) = n.as_u64() {
                if u <= i64::MAX as u64 {
                    Ok(LuaValue::Integer(u as i64))
                } else {
                    Ok(LuaValue::Number(u as f64))
                }
            } else {
                Ok(LuaValue::Number(n.as_f64().unwrap_or(0.0)))
            }
        }
        JsonValue::String(s) => Ok(LuaValue::String(lua.create_string(&s)?)),
        JsonValue::Array(arr) => {
            let tbl = lua.create_table_with_capacity(arr.len(), 0)?;
            for (idx, item) in arr.into_iter().enumerate() {
                tbl.raw_set(idx + 1, json_to_lua(lua, item)?)?;
            }
            Ok(LuaValue::Table(tbl))
        }
        JsonValue::Object(map) => {
            let tbl = lua.create_table_with_capacity(0, map.len())?;
            for (k, v) in map {
                tbl.raw_set(k, json_to_lua(lua, v)?)?;
            }
            Ok(LuaValue::Table(tbl))
        }
    }
}

pub fn register(lua: &Lua) -> LuaResult<LuaTable> {
    let array_mt = lua.create_table()?;
    lua.set_named_registry_value(ARRAY_MT_KEY, array_mt.clone())?;

    let tbl = lua.create_table()?;
    tbl.set("null", LuaValue::NULL)?;
    tbl.set("array_mt", array_mt.clone())?;
    tbl.set("empty_array_mt", array_mt)?;
    tbl.set(
        "encode",
        lua.create_function(|lua, val: LuaValue| {
            let jv = lua_to_json(lua, val, 0)?;
            serde_json::to_string(&jv)
                .map_err(|e| LuaError::RuntimeError(format!("cjson encode: {e}")))
        })?,
    )?;
    tbl.set(
        "decode",
        lua.create_function(|lua, s: LuaString| {
            let text = s.to_str().map_err(|e| {
                LuaError::RuntimeError(format!("Expected valid UTF-8 JSON string: {e}"))
            })?;
            let jv: JsonValue = serde_json::from_str(&text)
                .map_err(|e| LuaError::RuntimeError(format!("Expected value: {e}")))?;
            json_to_lua(lua, jv)
        })?,
    )?;
    Ok(tbl)
}
