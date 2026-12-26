//! AIR functions the passes have no lowering for, written out at the call from functions they do have.
//!
//! Every one is straight-line code: no helper call, so a value never has to cross one. A vector of a function that is
//! known for scalars is done lane by lane. `NVMTL_NO_AIR_FILL=1` leaves the module as it is.
use std::borrow::Cow;
use std::collections::BTreeSet;

/// The subgroup lane of this thread, 0..31: no AIR function gives it to a body (passes/air_calls/integer_simd.rs).
pub(crate) const LANE: &str = "air.nvmtl_simd_lane.i32";

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
enum Scalar {
    Int(u32),
    Half,
    Float,
}

impl Scalar {
    fn parse(ty: &str) -> Option<Self> {
        Some(match ty {
            "i1" => Self::Int(1),
            "i8" => Self::Int(8),
            "i16" => Self::Int(16),
            "i32" => Self::Int(32),
            "i64" => Self::Int(64),
            "half" => Self::Half,
            "float" => Self::Float,
            _ => return None,
        })
    }
    fn text(self) -> String {
        match self {
            Self::Int(n) => format!("i{n}"),
            Self::Half => "half".into(),
            Self::Float => "float".into(),
        }
    }
    fn suffix(self) -> String {
        match self {
            Self::Int(n) => format!("i{n}"),
            Self::Half => "f16".into(),
            Self::Float => "f32".into(),
        }
    }
    fn is_float(self) -> bool {
        !matches!(self, Self::Int(_))
    }
}

/// `<3 x float>` as (3, float); a scalar has one lane.
fn shape(ty: &str) -> Option<(u32, Scalar)> {
    if let Some(inner) = ty.strip_prefix('<').and_then(|t| t.strip_suffix('>')) {
        let (n, elem) = inner.split_once(" x ")?;
        return Some((n.trim().parse().ok()?, Scalar::parse(elem.trim())?));
    }
    Some((1, Scalar::parse(ty)?))
}

struct Fill {
    out: String,
    id: usize,
    next: usize,
    declares: BTreeSet<String>,
}

impl Fill {
    fn t(&mut self, rhs: String) -> String {
        let name = format!("%nvfill.{}.{}_", self.id, self.next);
        self.next += 1;
        self.out.push_str(&format!("  {name} = {rhs}\n"));
        name
    }
    fn op(&mut self, op: &str, ty: &str, a: &str, b: &str) -> String {
        self.t(format!("{op} {ty} {a}, {b}"))
    }
    fn select(&mut self, cond: &str, ty: &str, a: &str, b: &str) -> String {
        self.t(format!("select i1 {cond}, {ty} {a}, {ty} {b}"))
    }
    fn cast(&mut self, op: &str, from: &str, value: &str, to: &str) -> String {
        if from == to {
            return value.to_string();
        }
        self.t(format!("{op} {from} {value} to {to}"))
    }
    fn call(&mut self, ret: &str, name: &str, args: &[(&str, &str)]) -> String {
        let types = args.iter().map(|a| a.0).collect::<Vec<_>>().join(", ");
        let list = args.iter().map(|a| format!("{} {}", a.0, a.1)).collect::<Vec<_>>().join(", ");
        self.declares.insert(format!("declare {ret} @{name}({types})"));
        self.t(format!("call {ret} @{name}({list})"))
    }

    fn median3(&mut self, ty: &str, signed: bool, a: &[String]) -> String {
        let (lt, gt) = if signed { ("icmp slt", "icmp sgt") } else { ("icmp ult", "icmp ugt") };
        let less = self.op(lt, ty, &a[0], &a[1]);
        let low = self.select(&less, ty, &a[0], &a[1]);
        let high = self.select(&less, ty, &a[1], &a[0]);
        let under = self.op(lt, ty, &high, &a[2]);
        let top = self.select(&under, ty, &high, &a[2]);
        let over = self.op(gt, ty, &low, &top);
        self.select(&over, ty, &low, &top)
    }

    fn mul_hi(&mut self, bits: u32, signed: bool, a: &str, b: &str) -> String {
        let ty = format!("i{bits}");
        if bits == 32 {
            let name = if signed { "air.mul_hi.s.i32" } else { "air.mul_hi.u.i32" };
            return self.call("i32", name, &[("i32", a), ("i32", b)]);
        }
        if bits < 32 {
            let ext = if signed { "sext" } else { "zext" };
            let a = self.cast(ext, &ty, a, "i32");
            let b = self.cast(ext, &ty, b, "i32");
            let product = self.op("mul", "i32", &a, &b);
            let high = self.op(if signed { "ashr" } else { "lshr" }, "i32", &product, &bits.to_string());
            return self.cast("trunc", "i32", &high, &ty);
        }
        const LOW: &str = "4294967295";
        let al = self.op("and", "i64", a, LOW);
        let ah = self.op("lshr", "i64", a, "32");
        let bl = self.op("and", "i64", b, LOW);
        let bh = self.op("lshr", "i64", b, "32");
        let ll = self.op("mul", "i64", &al, &bl);
        let lh = self.op("mul", "i64", &al, &bh);
        let hl = self.op("mul", "i64", &ah, &bl);
        let hh = self.op("mul", "i64", &ah, &bh);
        let carry = self.op("lshr", "i64", &ll, "32");
        let m1 = self.op("and", "i64", &lh, LOW);
        let m2 = self.op("and", "i64", &hl, LOW);
        let mid = self.op("add", "i64", &carry, &m1);
        let mid = self.op("add", "i64", &mid, &m2);
        let mid = self.op("lshr", "i64", &mid, "32");
        let u1 = self.op("lshr", "i64", &lh, "32");
        let u2 = self.op("lshr", "i64", &hl, "32");
        let high = self.op("add", "i64", &hh, &u1);
        let high = self.op("add", "i64", &high, &u2);
        let high = self.op("add", "i64", &high, &mid);
        if !signed {
            return high;
        }
        // a negative factor counts 2^64 too much of the other one
        let sa = self.op("ashr", "i64", a, "63");
        let sb = self.op("ashr", "i64", b, "63");
        let fa = self.op("and", "i64", &sa, b);
        let fb = self.op("and", "i64", &sb, a);
        let high = self.op("sub", "i64", &high, &fa);
        self.op("sub", "i64", &high, &fb)
    }

    fn mad_sat(&mut self, bits: u32, signed: bool, a: &[String]) -> String {
        let ty = format!("i{bits}");
        if bits == 32 {
            let name = if signed { "air.mad_sat.s.i32" } else { "air.mad_sat.u.i32" };
            return self.call("i32", name, &[("i32", &a[0]), ("i32", &a[1]), ("i32", &a[2])]);
        }
        if bits < 32 {
            let ext = if signed { "sext" } else { "zext" };
            let w: Vec<String> = a.iter().map(|v| self.cast(ext, &ty, v, "i32")).collect();
            let product = self.op("mul", "i32", &w[0], &w[1]);
            let sum = self.op("add", "i32", &product, &w[2]);
            let max = if signed { (1i64 << (bits - 1)) - 1 } else { (1i64 << bits) - 1 }.to_string();
            let over = self.op(if signed { "icmp sgt" } else { "icmp ugt" }, "i32", &sum, &max);
            let mut value = self.select(&over, "i32", &max, &sum);
            if signed {
                let min = (-(1i64 << (bits - 1))).to_string();
                let under = self.op("icmp slt", "i32", &value, &min);
                value = self.select(&under, "i32", &min, &value);
            }
            return self.cast("trunc", "i32", &value, &ty);
        }
        let high = self.mul_hi(64, signed, &a[0], &a[1]);
        let low = self.op("mul", "i64", &a[0], &a[1]);
        let sum = self.op("add", "i64", &low, &a[2]);
        let carried = self.op("icmp ult", "i64", &sum, &low);
        let carry = self.cast("zext", "i1", &carried, "i64");
        let high = self.op("add", "i64", &high, &carry);
        if !signed {
            let over = self.op("icmp ne", "i64", &high, "0");
            return self.select(&over, "i64", "-1", &sum);
        }
        let sign_c = self.op("ashr", "i64", &a[2], "63");
        let high = self.op("add", "i64", &high, &sign_c);
        let sign = self.op("ashr", "i64", &sum, "63");
        let fits = self.op("icmp eq", "i64", &high, &sign);
        let negative = self.op("icmp slt", "i64", &high, "0");
        let limit = self.select(&negative, "i64", "-9223372036854775808", "9223372036854775807");
        self.select(&fits, "i64", &sum, &limit)
    }

    fn next_after(&mut self, e: Scalar, a: &str, b: &str) -> String {
        let (ty, int, sign) = if e == Scalar::Half {
            ("half", "i16", "-32768")
        } else {
            ("float", "i32", "-2147483648")
        };
        let abits = self.cast("bitcast", ty, a, int);
        let bbits = self.cast("bitcast", ty, b, int);
        let up = self.op("add", int, &abits, "1");
        let down = self.op("sub", int, &abits, "1");
        let less = self.op("fcmp olt", ty, a, b);
        let negative = self.op("icmp slt", int, &abits, "0");
        let away = self.op("xor", "i1", &less, &negative);
        let step = self.select(&away, int, &up, &down);
        let bsign = self.op("and", int, &bbits, sign);
        let tiny = self.op("or", int, &bsign, "1");
        // on the bits: a comparison with a denormal may see zero
        let magnitude = self.op("shl", int, &abits, "1");
        let zero = self.op("icmp eq", int, &magnitude, "0");
        let step = self.select(&zero, int, &tiny, &step);
        let bmagnitude = self.op("shl", int, &bbits, "1");
        let both = self.op("or", int, &magnitude, &bmagnitude);
        let zeros = self.op("icmp eq", int, &both, "0");
        let bits_equal = self.op("icmp eq", int, &abits, &bbits);
        let same = self.op("or", "i1", &zeros, &bits_equal);
        let value = self.select(&same, int, &bbits, &step);
        let value = self.cast("bitcast", int, &value, ty);
        let ordered = self.op("fcmp ord", ty, a, b);
        let nan = self.op("fadd", ty, a, b);
        self.select(&ordered, ty, &value, &nan)
    }

    fn reverse64(&mut self, x: &str) -> String {
        let low = self.cast("trunc", "i64", x, "i32");
        let high = self.op("lshr", "i64", x, "32");
        let high = self.cast("trunc", "i64", &high, "i32");
        let low = self.call("i32", "air.reverse_bits.i32", &[("i32", &low)]);
        let high = self.call("i32", "air.reverse_bits.i32", &[("i32", &high)]);
        let low = self.cast("zext", "i32", &low, "i64");
        let high = self.cast("zext", "i32", &high, "i64");
        let low = self.op("shl", "i64", &low, "32");
        self.op("or", "i64", &low, &high)
    }

    fn quad_lane(&mut self) -> String {
        let lane = self.call("i32", LANE, &[]);
        self.op("and", "i32", &lane, "3")
    }

    /// The value of `x` on lane `q` of the quad, and whether that lane runs.
    fn quad_value(&mut self, ty: &str, suffix: &str, x: &str, mask: &str, q: u32) -> (String, String) {
        let value = self.call(ty, &format!("air.quad_broadcast.{suffix}"), &[(ty, x), ("i16", &q.to_string())]);
        let bit = self.op("and", "i32", mask, &(1 << q).to_string());
        let runs = self.op("icmp ne", "i32", &bit, "0");
        (value, runs)
    }

    fn quad_mask(&mut self) -> String {
        let mask = self.call("i16", "air.quad_active_threads_mask", &[]);
        self.cast("zext", "i16", &mask, "i32")
    }

    fn quad_ballot(&mut self, own: &str) -> String {
        let word = self.call("i32", "air.simd_ballot.i32", &[("i1", own)]);
        let lane = self.call("i32", LANE, &[]);
        let first = self.op("and", "i32", &lane, "28");
        let word = self.op("lshr", "i32", &word, &first);
        self.op("and", "i32", &word, "15")
    }

    fn quad_fold(&mut self, ty: &str, suffix: &str, x: &str, what: &str, scan: Option<&str>) -> Option<String> {
        let (lanes, e) = shape(ty)?;
        let float = e.is_float();
        let signed = suffix.starts_with("s.");
        let ends = match e {
            Scalar::Int(n) if signed => ((-1i64 << (n - 1)).to_string(), (!(-1i64 << (n - 1))).to_string()),
            _ => ("0".to_string(), "-1".to_string()),
        };
        let identity = match (what, float) {
            ("min", false) => &ends.1,
            ("max", false) => &ends.0,
            ("sum", true) => "-0.0",
            ("sum" | "or" | "xor", false) => "0",
            ("product", true) => "1.0",
            ("product", false) => "1",
            ("and", false) => "-1",
            ("min", true) if e == Scalar::Half => "0xH7C00",
            ("max", true) if e == Scalar::Half => "0xHFC00",
            ("min", true) => "0x7FF0000000000000",
            ("max", true) => "0xFFF0000000000000",
            _ => return None,
        };
        let mut total = if lanes == 1 {
            identity.to_string()
        } else {
            let lane = format!("{} {identity}", e.text());
            format!("<{}>", vec![lane; lanes as usize].join(", "))
        };
        let mask = self.quad_mask();
        let me = match scan {
            Some(_) => self.quad_lane(),
            None => String::new(),
        };
        for q in 0..4 {
            let (value, mut takes) = self.quad_value(ty, suffix, x, &mask, q);
            if let Some(compare) = scan {
                let before = self.op(compare, "i32", &me, &q.to_string());
                takes = self.op("and", "i1", &takes, &before);
            }
            let next = match (what, float) {
                ("sum", true) => self.op("fadd", ty, &total, &value),
                ("sum", false) => self.op("add", ty, &total, &value),
                ("product", true) => self.op("fmul", ty, &total, &value),
                ("product", false) => self.op("mul", ty, &total, &value),
                ("and" | "or" | "xor", false) => self.op(what, ty, &total, &value),
                (_, _) => {
                    let compare = match (what, float, signed) {
                        ("min", true, _) => "fcmp olt",
                        (_, true, _) => "fcmp ogt",
                        ("min", _, true) => "icmp slt",
                        ("min", _, false) => "icmp ult",
                        (_, _, true) => "icmp sgt",
                        _ => "icmp ugt",
                    };
                    let better = self.op(compare, ty, &value, &total);
                    let cond = if lanes == 1 { "i1".to_string() } else { format!("<{lanes} x i1>") };
                    self.t(format!("select {cond} {better}, {ty} {value}, {ty} {total}"))
                }
            };
            total = self.select(&takes, ty, &next, &total);
        }
        Some(total)
    }

    fn quad(&mut self, family: &str, ty: &str, suffix: &str, a: &[String]) -> Option<String> {
        Some(match family {
            "quad_sum" | "quad_and" | "quad_or" | "quad_xor" | "quad_min" | "quad_max" | "quad_product" => {
                self.quad_fold(ty, suffix, &a[0], &family[5..], None)?
            }
            "quad_prefix_inclusive_sum" => self.quad_fold(ty, suffix, &a[0], "sum", Some("icmp uge"))?,
            "quad_prefix_exclusive_sum" => self.quad_fold(ty, suffix, &a[0], "sum", Some("icmp ugt"))?,
            "quad_prefix_inclusive_product" => self.quad_fold(ty, suffix, &a[0], "product", Some("icmp uge"))?,
            "quad_prefix_exclusive_product" => self.quad_fold(ty, suffix, &a[0], "product", Some("icmp ugt"))?,
            "quad_broadcast_first" => {
                let mask = self.quad_mask();
                let mut value = self.quad_value(ty, suffix, &a[0], &mask, 3).0;
                for q in (0..3).rev() {
                    let (lane, runs) = self.quad_value(ty, suffix, &a[0], &mask, q);
                    value = self.select(&runs, ty, &lane, &value);
                }
                value
            }
            "quad_shuffle_and_fill_up" | "quad_shuffle_and_fill_down" => {
                let delta = self.cast("zext", "i16", &a[2], "i32");
                let modulo = self.cast("zext", "i16", &a[3], "i32");
                let none = self.op("icmp eq", "i32", &modulo, "0");
                let modulo = self.select(&none, "i32", "1", &modulo);
                let me = self.quad_lane();
                let local = self.op("urem", "i32", &me, &modulo);
                let base = self.op("sub", "i32", &me, &local);
                let (inside, wrapped) = if family.ends_with("up") {
                    let inside = self.op("icmp uge", "i32", &local, &delta);
                    let step = self.op("urem", "i32", &delta, &modulo);
                    let lifted = self.op("add", "i32", &local, &modulo);
                    (inside, self.op("sub", "i32", &lifted, &step))
                } else {
                    let source = self.op("add", "i32", &local, &delta);
                    (self.op("icmp ult", "i32", &source, &modulo), source)
                };
                let source = self.op("urem", "i32", &wrapped, &modulo);
                let source = self.op("add", "i32", &base, &source);
                let source = self.cast("trunc", "i32", &source, "i16");
                let name = format!("air.quad_shuffle.{suffix}");
                let data = self.call(ty, &name, &[(ty, &a[0]), ("i16", &source)]);
                let fill = self.call(ty, &name, &[(ty, &a[1]), ("i16", &source)]);
                self.select(&inside, ty, &data, &fill)
            }
            _ => return None,
        })
    }

    /// The float in `value` (half or float) as float, and back.
    fn widen(&mut self, e: Scalar, value: &str) -> String {
        self.cast("fpext", &e.text(), value, "float")
    }
    fn narrow(&mut self, e: Scalar, value: &str) -> String {
        self.cast("fptrunc", "float", value, &e.text())
    }

    fn unpack(&mut self, format: &str, e: Scalar, arg_ty: &str, x: &str) -> Option<Vec<String>> {
        let x = self.cast("zext", arg_ty, x, "i32");
        let unorm = |f: &mut Self, shift: u32, bits: u32| {
            let v = f.op("lshr", "i32", &x, &shift.to_string());
            let max = (1u32 << bits) - 1;
            let v = f.op("and", "i32", &v, &max.to_string());
            let v = f.t(format!("uitofp i32 {v} to float"));
            let v = f.op("fdiv", "float", &v, &format!("{max}.0"));
            f.narrow(e, &v)
        };
        Some(match format {
            "unorm1x8" => vec![unorm(self, 0, 8)],
            "unorm.rgb565" => vec![unorm(self, 0, 5), unorm(self, 5, 6), unorm(self, 11, 5)],
            // an 11 or 10 bit float is a half without its sign and its last 4 or 5 mantissa bits
            "unorm.rg11b10f" => [(0u32, 2047u32, 4u32), (11, 2047, 4), (22, 1023, 5)]
                .into_iter()
                .map(|(shift, mask, up)| {
                    let v = self.op("lshr", "i32", &x, &shift.to_string());
                    let v = self.op("and", "i32", &v, &mask.to_string());
                    let v = self.op("shl", "i32", &v, &up.to_string());
                    let v = self.cast("trunc", "i32", &v, "i16");
                    let v = self.cast("bitcast", "i16", &v, "half");
                    self.cast("fpext", "half", &v, &e.text())
                })
                .collect(),
            "unorm.rgb9e5" => {
                let exponent = self.op("lshr", "i32", &x, "27");
                let biased = self.op("add", "i32", &exponent, "103"); // 127 - 15 - 9
                let scale = self.op("shl", "i32", &biased, "23");
                let scale = self.cast("bitcast", "i32", &scale, "float");
                [0u32, 9, 18]
                    .into_iter()
                    .map(|shift| {
                        let v = self.op("lshr", "i32", &x, &shift.to_string());
                        let v = self.op("and", "i32", &v, "511");
                        let v = self.t(format!("uitofp i32 {v} to float"));
                        let v = self.op("fmul", "float", &v, &scale);
                        self.narrow(e, &v)
                    })
                    .collect()
            }
            _ => return None,
        })
    }

    /// `x` limited to 0..=max; NaN gives 0.
    fn limit(&mut self, x: &str, max: &str) -> String {
        let positive = self.op("fcmp ogt", "float", x, "0.0");
        let x = self.select(&positive, "float", x, "0.0");
        let under = self.op("fcmp olt", "float", &x, max);
        self.select(&under, "float", &x, max)
    }

    fn pack(&mut self, format: &str, e: Scalar, ret: &str, a: &[String]) -> Option<String> {
        let a: Vec<String> = a.iter().map(|v| self.widen(e, v)).collect();
        let word = match format {
            "unorm1x8" => {
                let v = self.limit(&a[0], "1.0");
                let v = self.op("fmul", "float", &v, "255.0");
                let v = self.call("float", "air.rint.f32", &[("float", &v)]);
                self.t(format!("fptoui float {v} to i32"))
            }
            "unorm.rg11b10f" if a.len() == 3 => {
                let mut word = "0".to_string();
                for (v, (shift, drop)) in a.iter().zip([(0u32, 4u32), (11, 4), (22, 5)]) {
                    let h = self.cast("fptrunc", "float", v, "half");
                    let near = self.cast("fpext", "half", &h, "float");
                    let v2 = self.cast("bitcast", "half", &h, "i16");
                    let v2 = self.cast("zext", "i16", &v2, "i32");
                    // one more bit says on which side of the half the number was, so that rounding twice is rounding once
                    let v2 = self.op("shl", "i32", &v2, "1");
                    let below = self.op("fcmp olt", "float", &near, v);
                    let below = self.cast("zext", "i1", &below, "i32");
                    let above = self.op("fcmp ogt", "float", &near, v);
                    let above = self.cast("zext", "i1", &above, "i32");
                    let v = self.op("add", "i32", &v2, &below);
                    let v = self.op("sub", "i32", &v, &above);
                    let drop = drop + 1;
                    let odd = self.op("lshr", "i32", &v, &drop.to_string());
                    let odd = self.op("and", "i32", &odd, "1");
                    let up = self.op("add", "i32", &v, &((1u32 << (drop - 1)) - 1).to_string());
                    let up = self.op("add", "i32", &up, &odd);
                    let r = self.op("lshr", "i32", &up, &drop.to_string());
                    let negative = self.op("icmp ugt", "i32", &v2, "65535");
                    let r = self.select(&negative, "i32", "0", &r);
                    let r = self.op("shl", "i32", &r, &shift.to_string());
                    word = self.op("or", "i32", &word, &r);
                }
                word
            }
            "unorm.rgb9e5" if a.len() == 3 => {
                let c: Vec<String> = a.iter().map(|v| self.limit(v, "65408.0")).collect();
                let m = self.op("fcmp ogt", "float", &c[0], &c[1]);
                let m = self.select(&m, "float", &c[0], &c[1]);
                let n = self.op("fcmp ogt", "float", &m, &c[2]);
                let m = self.select(&n, "float", &m, &c[2]);
                let bits = self.cast("bitcast", "float", &m, "i32");
                let exponent = self.op("lshr", "i32", &bits, "23");
                let above = self.op("icmp ugt", "i32", &exponent, "111");
                let exponent = self.op("sub", "i32", &exponent, "111"); // -127 + 15 + 1
                let exponent = self.select(&above, "i32", &exponent, "0");
                let scale = |f: &mut Self, exponent: &str| {
                    let s = f.op("sub", "i32", "151", exponent); // 127 + 15 + 9
                    let s = f.op("shl", "i32", &s, "23");
                    f.cast("bitcast", "i32", &s, "float")
                };
                let mantissa = |f: &mut Self, v: &str, s: &str| {
                    let v = f.op("fmul", "float", v, s);
                    let v = f.op("fadd", "float", &v, "0.5");
                    f.t(format!("fptoui float {v} to i32"))
                };
                let s = scale(self, &exponent);
                let largest = mantissa(self, &m, &s);
                let full = self.op("icmp ugt", "i32", &largest, "511");
                let one = self.cast("zext", "i1", &full, "i32");
                let exponent = self.op("add", "i32", &exponent, &one);
                let s = scale(self, &exponent);
                let mut word = self.op("shl", "i32", &exponent, "27");
                for (v, shift) in c.iter().zip([0u32, 9, 18]) {
                    let v = mantissa(self, v, &s);
                    let v = self.op("shl", "i32", &v, &shift.to_string());
                    word = self.op("or", "i32", &word, &v);
                }
                word
            }
            _ => return None,
        };
        Some(self.cast("trunc", "i32", &word, ret))
    }

    /// `atomic<float>`: the same operation on the bits. Addition and subtraction have their own lowering.
    fn atomic(&mut self, name: &str, args: &[(String, String)]) -> Option<String> {
        let int = name.replace(".f32", ".i32");
        let mut list: Vec<(String, String)> = args.to_vec();
        for a in list.iter_mut().filter(|a| a.0 == "float") {
            *a = ("i32".into(), self.cast("bitcast", "float", &a.1, "i32"));
        }
        if name.contains(".cmpxchg.") {
            // the expected value is behind the second pointer, which gets the value found
            let expected = args.get(1)?.1.clone();
            let slot = self.t("alloca i32, align 4".into());
            let value = self.t(format!("load float, ptr {expected}, align 4"));
            let value = self.cast("bitcast", "float", &value, "i32");
            self.out.push_str(&format!("  store i32 {value}, ptr {slot}, align 4\n"));
            list[1].1 = slot.clone();
            let refs: Vec<(&str, &str)> = list.iter().map(|a| (a.0.as_str(), a.1.as_str())).collect();
            let found = self.call("i32", &int, &refs);
            let left = self.t(format!("load i32, ptr {slot}, align 4"));
            let left = self.cast("bitcast", "i32", &left, "float");
            self.out.push_str(&format!("  store float {left}, ptr {expected}, align 4\n"));
            return Some(self.cast("bitcast", "i32", &found, "float"));
        }
        let refs: Vec<(&str, &str)> = list.iter().map(|a| (a.0.as_str(), a.1.as_str())).collect();
        if name.contains(".store.") {
            let types = refs.iter().map(|a| a.0).collect::<Vec<_>>().join(", ");
            let values = refs.iter().map(|a| format!("{} {}", a.0, a.1)).collect::<Vec<_>>().join(", ");
            self.declares.insert(format!("declare void @{int}({types})"));
            self.out.push_str(&format!("  call void @{int}({values})\n"));
            return Some(String::new());
        }
        let found = self.call("i32", &int, &refs);
        Some(self.cast("bitcast", "i32", &found, "float"))
    }
}

/// `air.` name without its type: ("median3.s", "median3", true) for `median3.s.v3i32`.
fn family(name: &str) -> Option<(&str, bool)> {
    let body = name.strip_prefix("air.")?;
    let base = body.rsplit_once('.').map_or(body, |(b, _)| b);
    Some(match base.strip_suffix(".s") {
        Some(b) => (b, true),
        None => (base.strip_suffix(".u").unwrap_or(base), false),
    })
}

/// Whether this module's declaration of `name` needs writing out.
fn wanted(name: &str, ret: &str) -> bool {
    let Some((base, _)) = family(name) else { return false };
    if matches!(name, "air.quad_ballot" | "air.quad_all" | "air.quad_any") || base.starts_with("simd_vote_") || base.starts_with("quad_vote_")
        || base == "simd_active_threads_mask"
    {
        return true;
    }
    if name.starts_with("air.atomic.") {
        return name.ends_with(".f32")
            && [".load.", ".store.", ".xchg.", ".cmpxchg."].iter().any(|op| name.contains(op));
    }
    if let Some(format) = base.strip_prefix("unpack.").or_else(|| base.strip_prefix("pack.")) {
        return matches!(format, "unorm1x8" | "unorm.rg11b10f" | "unorm.rgb9e5")
            || (format == "unorm.rgb565" && base.starts_with("unpack."));
    }
    let Some((lanes, e)) = shape(ret) else { return false };
    match base {
        "median3" => !e.is_float(),
        "rotate" | "mul_hi" | "mad_hi" | "mad_sat" => lanes > 1 || e != Scalar::Int(32),
        "clz" | "ctz" | "sinpi" | "cospi" | "tanpi" | "fast_sinpi" | "fast_cospi" | "fast_tanpi" => lanes > 1,
        "extract_bits" | "insert_bits" => lanes > 1 && e == Scalar::Int(64),
        "reverse_bits" => e == Scalar::Int(64) || (lanes > 1 && e != Scalar::Int(32)),
        "ldexp" => e == Scalar::Half,
        "nextafter" => e.is_float(),
        "simd_shuffle_rotate_up" | "quad_shuffle_rotate_up" => true,
        // their older lowering took threads that do not run
        "quad_sum" | "quad_min" | "quad_max" => true,
        "quad_and" | "quad_or" | "quad_xor" | "quad_product" | "quad_prefix_inclusive_sum"
        | "quad_prefix_exclusive_sum" | "quad_prefix_inclusive_product" | "quad_prefix_exclusive_product"
        | "quad_broadcast_first" | "quad_shuffle_and_fill_up" | "quad_shuffle_and_fill_down" => true,
        _ => false,
    }
}

fn split_args(text: &str) -> Vec<&str> {
    let (mut depth, mut start, mut out) = (0i32, 0usize, Vec::new());
    for (i, c) in text.char_indices() {
        match c {
            '(' | '<' | '[' | '{' => depth += 1,
            ')' | '>' | ']' | '}' => depth -= 1,
            ',' if depth == 0 => {
                out.push(text[start..i].trim());
                start = i + 1;
            }
            _ => {}
        }
    }
    if !text[start..].trim().is_empty() {
        out.push(text[start..].trim());
    }
    out
}

/// `<2 x i32> noundef %x` as (type, value); a pointer keeps its address space and loses its attributes.
fn typed_value(arg: &str) -> Option<(String, String)> {
    let (ty, rest) = if arg.starts_with('<') {
        let end = arg.find('>')? + 1;
        (arg[..end].to_string(), arg[end..].trim())
    } else {
        let (ty, rest) = arg.split_once(' ')?;
        match rest.strip_prefix("addrspace(") {
            Some(r) if ty == "ptr" => {
                let (space, rest) = r.split_once(')')?;
                (format!("ptr addrspace({space})"), rest.trim())
            }
            _ => (ty.to_string(), rest.trim()),
        }
    };
    let mut value = rest;
    loop {
        let word = value.split([' ', '(']).next()?;
        let attribute = matches!(
            word,
            "noundef" | "nocapture" | "captures" | "readonly" | "writeonly" | "readnone" | "nonnull" | "noalias"
                | "zeroext" | "signext" | "align" | "dereferenceable" | "nofree" | "range"
        );
        if !attribute {
            break;
        }
        value = value[word.len()..].trim_start();
        if value.starts_with('(') {
            let mut depth = 0;
            let end = value.char_indices().find_map(|(i, c)| {
                depth += i32::from(c == '(') - i32::from(c == ')');
                (depth == 0).then_some(i)
            })?;
            value = value[end + 1..].trim_start();
        } else if word == "align" {
            value = value.split_once(' ')?.1.trim_start();
        }
    }
    Some((ty, value.to_string()))
}

fn scalar_fill(f: &mut Fill, name: &str, base: &str, signed: bool, e: Scalar, args: &[(String, String)]) -> Option<String> {
    let ty = e.text();
    let v: Vec<String> = args.iter().map(|a| a.1.clone()).collect();
    let bits = if let Scalar::Int(n) = e { n } else { 0 };
    Some(match base {
        "median3" => f.median3(&ty, signed, &v),
        "mul_hi" => f.mul_hi(bits, signed, &v[0], &v[1]),
        "mad_hi" => {
            let high = f.mul_hi(bits, signed, &v[0], &v[1]);
            f.op("add", &ty, &high, &v[2])
        }
        "mad_sat" => f.mad_sat(bits, signed, &v),
        "rotate" => {
            let last = (bits - 1).to_string();
            let left = f.op("and", &ty, &v[1], &last);
            let back = f.op("sub", &ty, "0", &v[1]);
            let right = f.op("and", &ty, &back, &last);
            let high = f.op("shl", &ty, &v[0], &left);
            let low = f.op("lshr", &ty, &v[0], &right);
            f.op("or", &ty, &high, &low)
        }
        "reverse_bits" if bits == 64 => f.reverse64(&v[0]),
        "nextafter" => f.next_after(e, &v[0], &v[1]),
        "ldexp" => {
            let x = f.widen(e, &v[0]);
            let x = f.call("float", "air.ldexp.f32", &[("float", &x), ("i32", &v[1])]);
            f.narrow(e, &x)
        }
        // known for scalars
        _ => {
            let stem = name.rsplit_once('.')?.0;
            let list: Vec<(&str, &str)> = args.iter().map(|a| (a.0.as_str(), a.1.as_str())).collect();
            f.call(&ty, &format!("{stem}.{}", e.suffix()), &list)
        }
    })
}

/// The value of the whole call, or None to leave it alone. An empty text is a call without a value.
fn fill(f: &mut Fill, name: &str, ret: &str, args: &[(String, String)]) -> Option<String> {
    let (base, signed) = family(name)?;
    if name.starts_with("air.atomic.") {
        return f.atomic(name, args);
    }
    // a vote is the word a ballot gave, asked about the threads that run
    if base == "simd_active_threads_mask" {
        let word = f.call("i64", "air.simd_ballot.i64", &[("i1", "true")]);
        return Some(f.cast("trunc", "i64", &word, ret));
    }
    if let Some(question) = base.strip_prefix("simd_vote_").or_else(|| base.strip_prefix("quad_vote_")) {
        let (ty, word) = args.first()?;
        let active = if base.starts_with("simd") {
            let word = f.call("i64", "air.simd_ballot.i64", &[("i1", "true")]);
            f.cast("trunc", "i64", &word, ty)
        } else {
            f.call("i16", "air.quad_active_threads_mask", &[])
        };
        let voted = f.op("and", ty, word, &active);
        return Some(match question {
            "all" => f.op("icmp eq", ty, &voted, &active),
            "any" => f.op("icmp ne", ty, &voted, "0"),
            _ => return None,
        });
    }
    let suffix = {
        let tail = name.rsplit_once('.')?.1;
        match (name.contains(".s."), name.contains(".u.")) {
            (true, _) => format!("s.{tail}"),
            (_, true) => format!("u.{tail}"),
            _ => tail.to_string(),
        }
    };
    let values: Vec<String> = args.iter().map(|a| a.1.clone()).collect();
    if name == "air.quad_ballot" {
        let word = f.quad_ballot(&values[0]);
        return Some(f.cast("trunc", "i32", &word, ret));
    }
    if name == "air.quad_all" || name == "air.quad_any" {
        let word = f.quad_ballot(&values[0]);
        if name.ends_with("any") {
            return Some(f.op("icmp ne", "i32", &word, "0"));
        }
        let mask = f.quad_mask();
        return Some(f.op("icmp eq", "i32", &word, &mask));
    }
    if let Some(kind) = base.strip_suffix("_shuffle_rotate_up") {
        let back = f.op("sub", "i16", "0", &values[1]);
        let back = f.op("and", "i16", &back, if kind == "simd" { "31" } else { "3" });
        return Some(f.call(ret, &format!("air.{kind}_shuffle_rotate_down.{suffix}"), &[(ret, &values[0]), ("i16", &back)]));
    }
    if base.starts_with("quad_") {
        return f.quad(base, ret, &suffix, &values);
    }
    if let Some(format) = base.strip_prefix("unpack.") {
        let (lanes, e) = shape(ret)?;
        let parts = f.unpack(format, e, &args.first()?.0, &values[0])?;
        if lanes == 1 {
            return parts.into_iter().next();
        }
        return Some(join(f, ret, e, &parts));
    }
    if let Some(format) = base.strip_prefix("pack.") {
        let (lanes, e) = shape(&args.first()?.0)?;
        let parts = split(f, &args[0].0, lanes, e, &values[0]);
        return f.pack(format, e, ret, &parts);
    }
    let (lanes, e) = shape(ret)?;
    if lanes == 1 {
        return scalar_fill(f, name, base, signed, e, args);
    }
    let mut columns = Vec::new();
    for (ty, value) in args {
        let (n, arg_e) = shape(ty)?;
        columns.push(if n == 1 {
            vec![(ty.clone(), value.clone()); lanes as usize]
        } else {
            split(f, ty, n, arg_e, value).into_iter().map(|v| (arg_e.text(), v)).collect()
        });
    }
    let mut parts = Vec::new();
    for lane in 0..lanes as usize {
        let one: Vec<(String, String)> = columns.iter().map(|c| c[lane].clone()).collect();
        parts.push(scalar_fill(f, name, base, signed, e, &one)?);
    }
    Some(join(f, ret, e, &parts))
}

fn split(f: &mut Fill, ty: &str, lanes: u32, _e: Scalar, value: &str) -> Vec<String> {
    if lanes == 1 {
        return vec![value.to_string()];
    }
    (0..lanes).map(|i| f.t(format!("extractelement {ty} {value}, i32 {i}"))).collect()
}

fn join(f: &mut Fill, ty: &str, e: Scalar, parts: &[String]) -> String {
    let mut whole = "undef".to_string();
    for (i, part) in parts.iter().enumerate() {
        whole = f.t(format!("insertelement {ty} {whole}, {} {part}, i32 {i}", e.text()));
    }
    whole
}

/// (result with ` = `, return type, name, arguments) of a call line.
fn parse_call(line: &str) -> Option<(&str, &str, &str, &str)> {
    let at = line.find(" @air.")?;
    let (head, rest) = (&line[..at], &line[at + 2..]);
    let (name, rest) = rest.split_once('(')?;
    let mut depth = 1;
    let end = rest.char_indices().find_map(|(i, c)| {
        depth += i32::from(c == '(') - i32::from(c == ')');
        (depth == 0).then_some(i)
    })?;
    let trimmed = head.trim_start();
    let (result, call) = match trimmed.split_once(" = ") {
        Some((r, c)) if r.starts_with('%') => (r, c),
        _ => ("", trimmed),
    };
    let ret = call.split_once("call ")?.1;
    // fast-math flags and attributes come before the type
    let ret = match ret.rfind('<') {
        Some(i) => &ret[i..],
        None => ret.rsplit(' ').next()?,
    };
    Some((result, ret, name, &rest[..end]))
}

/// Nearest texel, nearest level, clamped to the edge, every level.
const READ_SAMPLER_WORD: i64 = 0x007b_ff00_0008_2049;
const READ_SAMPLER: &str = "@__air_sampler_state.nvmtl_read";

/// A cube read becomes a sample at the texel's centre (passes/air_calls/images/fetch_coord.rs) and names the sampler
/// `air.get_read_sampler` gives, which is no real one: the slot got the plugin's stand-in, which reads level 0 only and
/// averages. The call gets a sampler of its own instead, listed like any constexpr one.
pub(crate) fn give_cube_reads_a_sampler(san_ll: &str) -> Cow<'_, str> {
    const READS: [&str; 2] = ["@air.read_texture_cube", "@air.read_depth_cube"];
    if !READS.iter().any(|name| san_ll.contains(name)) || san_ll.contains(READ_SAMPLER) {
        return Cow::Borrowed(san_ll);
    }
    let mut out = String::with_capacity(san_ll.len() + 512);
    let mut changed = false;
    for line in san_ll.split_inclusive('\n') {
        if line.contains("call ") && READS.iter().any(|name| line.contains(name)) {
            if let Some((head, rest)) = line.split_once(", ptr addrspace(2) %") {
                if let Some((_, tail)) = rest.split_once(',') {
                    out.push_str(&format!("{head}, ptr addrspace(2) {READ_SAMPLER},{tail}"));
                    changed = true;
                    continue;
                }
            }
        }
        out.push_str(line);
    }
    if !out.ends_with('\n') {
        out.push('\n');
    }
    let (Some(at), Some(node)) = (
        super::inline_sampler::first_function_line_offset(&out),
        super::inline_sampler::next_metadata_id(&out),
    ) else {
        return Cow::Borrowed(san_ll);
    };
    if !changed {
        return Cow::Borrowed(san_ll);
    }
    out.insert_str(
        at,
        &format!("{READ_SAMPLER} = internal addrspace(2) constant [2 x i64] [i64 {READ_SAMPLER_WORD}, i64 0], align 8\n"),
    );
    match out.find("!air.sampler_states = !{") {
        Some(list) => out.insert_str(list + "!air.sampler_states = !{".len(), &format!("!{node}, ")),
        None => out.push_str(&format!("!air.sampler_states = !{{!{node}}}\n")),
    }
    out.push_str(&format!("!{node} = !{{!\"air.sampler_state\", ptr addrspace(2) {READ_SAMPLER}}}\n"));
    Cow::Owned(out)
}

pub(crate) fn fill_missing_functions(san_ll: &str) -> Cow<'_, str> {
    match give_cube_reads_a_sampler(san_ll) {
        Cow::Borrowed(san_ll) => fill_functions(san_ll),
        Cow::Owned(text) => Cow::Owned(fill_functions(&text).into_owned()),
    }
}

fn fill_functions(san_ll: &str) -> Cow<'_, str> {
    let names: BTreeSet<&str> = san_ll
        .lines()
        .filter(|line| line.starts_with("declare "))
        .filter_map(|line| {
            let (head, rest) = line.split_once(" @air.")?;
            let end = rest.find('(')?;
            let start = head.len() + 2;
            let name = &line[start..start + 4 + end];
            let ret = match head.rfind('<') {
                Some(i) => &head[i..],
                None => head.rsplit(' ').next()?,
            };
            wanted(name, ret).then_some(name)
        })
        .collect();
    if names.is_empty() || std::env::var_os("NVMTL_NO_AIR_FILL").is_some() {
        return Cow::Borrowed(san_ll);
    }
    let mut f = Fill { out: String::with_capacity(san_ll.len() + 4096), id: 0, next: 0, declares: BTreeSet::new() };
    let mut left: BTreeSet<&str> = BTreeSet::new();
    for line in san_ll.split_inclusive('\n') {
        let call = (line.contains("call ") && line.contains(" @air.") && !line.starts_with("declare "))
            .then(|| parse_call(line))
            .flatten()
            .filter(|call| names.contains(call.2));
        let Some((result, ret, name, args)) = call else {
            f.out.push_str(line);
            continue;
        };
        let start = f.out.len();
        let declares = f.declares.clone();
        f.id += 1;
        f.next = 0;
        let typed: Option<Vec<_>> = split_args(args).into_iter().map(typed_value).collect();
        match typed.and_then(|typed| fill(&mut f, name, ret, &typed)) {
            Some(value) if result.is_empty() || value.starts_with("%nvfill.") => {
                if !result.is_empty() {
                    let text = f.out[start..].replace(&value, result);
                    f.out.truncate(start);
                    f.out.push_str(&text);
                }
            }
            _ => {
                f.out.truncate(start);
                f.declares = declares;
                f.out.push_str(line);
                left.insert(name);
            }
        }
    }
    // declarations: the ones written out go, the ones used by what was written come
    let mut out = String::with_capacity(f.out.len() + 1024);
    for line in f.out.split_inclusive('\n') {
        if line.starts_with("declare ") {
            let name = line.split_once(" @").and_then(|(_, r)| r.split_once('(')).map(|(n, _)| n);
            if name.is_some_and(|n| names.contains(n) && !left.contains(n)) {
                continue;
            }
        }
        out.push_str(line);
    }
    if !out.ends_with('\n') {
        out.push('\n');
    }
    for declare in &f.declares {
        let name = declare.split_once(" @").and_then(|(_, r)| r.split_once('(')).map_or("", |(n, _)| n);
        let there = format!(" @{name}(");
        if !out.lines().any(|line| line.starts_with("declare ") && line.contains(&there)) {
            out.push_str(declare);
            out.push('\n');
        }
    }
    Cow::Owned(out)
}

#[cfg(test)]
mod tests {
    use super::*;

    const CALLS: &str = r#"define void @k(<3 x i64> %a, half %h, i1 %b, ptr addrspace(1) %p) {
entry:
  %m = tail call <3 x i64> @air.mad_sat.s.v3i64(<3 x i64> noundef %a, <3 x i64> %a, <3 x i64> splat (i64 3)) #4
  %l = tail call fast half @air.ldexp.f16(half %h, i32 2) #4
  %q = tail call i1 @air.quad_all(i1 %b) #3
  tail call void @air.atomic.global.store.f32(ptr addrspace(1) captures(none) %p, float 3.0, i32 0, i32 2, i1 true) #4
  ret void
}
declare <3 x i64> @air.mad_sat.s.v3i64(<3 x i64>, <3 x i64>, <3 x i64>) local_unnamed_addr #1
declare half @air.ldexp.f16(half, i32) local_unnamed_addr #1
declare i1 @air.quad_all(i1) local_unnamed_addr #1
declare void @air.atomic.global.store.f32(ptr addrspace(1) captures(none), float, i32, i32, i1) local_unnamed_addr #2
"#;

    #[test]
    fn known_modules_are_left_alone() {
        let ll = "  %r = call i32 @air.mul_hi.s.i32(i32 %a, i32 %b)\ndeclare i32 @air.mul_hi.s.i32(i32, i32)\n";
        assert!(matches!(fill_missing_functions(ll), Cow::Borrowed(_)));
    }

    #[test]
    fn every_call_and_declaration_is_replaced_and_the_results_keep_their_names() {
        let out = fill_missing_functions(CALLS);
        for gone in ["mad_sat.s.v3i64", "ldexp.f16", "@air.quad_all", "store.f32"] {
            assert!(!out.contains(gone), "{gone} is left: {out}");
        }
        for result in ["%m = insertelement", "%l = fptrunc", "%q = icmp eq"] {
            assert_eq!(out.matches(result).count(), 1, "{result}: {out}");
        }
        for new in ["float @air.ldexp.f32(float, i32)", "i32 @air.simd_ballot.i32(i1)", "void @air.atomic.global.store.i32("] {
            assert_eq!(out.matches(&format!("declare {new}")).count(), 1, "{new}: {out}");
        }
    }

    #[test]
    fn values_lose_their_attributes() {
        let v = |s: &str| typed_value(s).unwrap();
        assert_eq!(v("ptr addrspace(1) nonnull align 4 captures(none) %x"), ("ptr addrspace(1)".into(), "%x".into()));
        assert_eq!(v("<2 x i32> <i32 1, i32 2>"), ("<2 x i32>".into(), "<i32 1, i32 2>".into()));
        assert_eq!(v("i32 range(i32 0, 5) %y"), ("i32".into(), "%y".into()));
    }

    #[test]
    fn a_cube_read_names_a_listed_sampler() {
        let ll = "  %4 = tail call ptr addrspace(2) @air.get_read_sampler() #5\n\
                  define void @k() {\n  %5 = tail call { <4 x float>, i8 } @air.read_texture_cube.v4f32(ptr addrspace(1) %t, ptr addrspace(2) %4, <2 x i32> %1, i32 3, i32 %l, i32 0) #6\n}\n\
                  !air.sampler_states = !{!7}\n!7 = !{i32 1}\n";
        let out = fill_missing_functions(ll);
        assert!(out.contains("ptr addrspace(2) @__air_sampler_state.nvmtl_read, <2 x i32> %1"), "{out}");
        assert!(out.contains("!air.sampler_states = !{!8, !7}"), "{out}");
        assert_eq!(out.matches("constant [2 x i64]").count(), 1, "{out}");
    }
}
