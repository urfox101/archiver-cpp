"""Verify finite tables and SMT models for Archiver's numeric and indexing contracts."""

import itertools
import json
import re
import struct
from pathlib import Path

import z3


MAX_U16 = (1 << 16) - 1
MAX_U64 = (1 << 64) - 1
MAX_STREAM_SIZE = (1 << 63) - 1
EOCD_BYTES = 22
CENTRAL_HEADER_BYTES = 46
TAR_BLOCK = 512
SHA_BLOCK = 64


def check_smt(name, assumptions, query, expected):
    domain_solver = z3.Solver()
    domain_solver.set(timeout=5_000)
    domain_solver.add(*assumptions)
    domain = domain_solver.check()
    if domain != z3.sat:
        raise AssertionError(f"{name}: assumptions need a satisfiable domain, got {domain}")

    solver = z3.Solver()
    solver.set(timeout=5_000)
    solver.add(*assumptions, query)
    result = solver.check()
    if result != expected:
        explanation = solver.reason_unknown() if result == z3.unknown else ""
        if result == z3.sat:
            explanation = str(solver.model())
        raise AssertionError(f"{name}: expected {expected}, got {result} {explanation}")
    if expected == z3.unsat:
        print(f"PASS proof: {name}")
    else:
        print(f"PASS counterexample: {name} ({solver.model()})")


def prove(name, assumptions, claim):
    check_smt(name, assumptions, z3.Not(claim), z3.unsat)


def counterexample(name, assumptions, claim):
    check_smt(name, assumptions, z3.Not(claim), z3.sat)


def verify_zip():
    file_bytes, position, earlier, comment = z3.Ints("file_bytes position earlier comment")
    suffix_limit = EOCD_BYTES + MAX_U16
    suffix_bytes = z3.If(file_bytes < suffix_limit, file_bytes, suffix_limit)
    base = file_bytes - suffix_bytes
    local = position - base
    scan_domain = [EOCD_BYTES <= file_bytes, file_bytes <= MAX_STREAM_SIZE,
                   0 <= comment, comment <= MAX_U16]
    prove(
        "every EOCD length match lies in the complete suffix window",
        [*scan_domain, 0 <= position, position + EOCD_BYTES + comment == file_bytes],
        z3.And(0 <= local, local + EOCD_BYTES + comment <= suffix_bytes),
    )
    prove(
        "EOCD translation preserves the length predicate and safe fixed-field reads",
        [*scan_domain, 0 <= local, local + EOCD_BYTES <= suffix_bytes],
        z3.And(
            position >= 0,
            position + EOCD_BYTES <= file_bytes,
            (local + EOCD_BYTES + comment == suffix_bytes)
            == (position + EOCD_BYTES + comment == file_bytes),
        ),
    )
    prove(
        "EOCD translation preserves the earliest-to-latest candidate order",
        [*scan_domain, base <= earlier, base <= position,
         earlier + EOCD_BYTES <= file_bytes, position + EOCD_BYTES <= file_bytes],
        (earlier < position) == (earlier - base < local),
    )

    size64, offset64, length64 = z3.BitVecs("size64 offset64 length64", 64)
    checked = z3.And(z3.ULE(offset64, size64), z3.ULE(length64, size64 - offset64))
    wide_total = z3.ZeroExt(1, offset64) + z3.ZeroExt(1, length64)
    prove(
        "subrange guard is equivalent to an addition in one extra bit",
        [],
        checked == z3.ULE(wide_total, z3.ZeroExt(1, size64)),
    )

    directory_start, directory_bytes, cursor = z3.Ints("directory_start directory_bytes cursor")
    path_bytes, extra_bytes, comment_bytes = z3.Ints("path_bytes extra_bytes comment_bytes")
    record_bytes = CENTRAL_HEADER_BYTES + path_bytes + extra_bytes + comment_bytes
    record_domain = [
        0 <= directory_start,
        0 <= directory_bytes,
        directory_start + directory_bytes <= file_bytes,
        file_bytes <= MAX_STREAM_SIZE,
        0 <= cursor,
        cursor <= directory_bytes,
        *[z3.And(0 <= count, count <= MAX_U16)
          for count in (path_bytes, extra_bytes, comment_bytes)],
    ]
    absolute_position = directory_start + cursor
    absolute_end = directory_start + directory_bytes
    fits = record_bytes <= directory_bytes - cursor
    prove(
        "relative central-directory checks preserve the absolute record checks",
        record_domain,
        fits == (absolute_position + record_bytes <= absolute_end),
    )
    name_end = cursor + CENTRAL_HEADER_BYTES + path_bytes
    prove(
        "accepted ZIP records advance and all fixed and variable fields stay in range",
        [*record_domain, fits],
        z3.And(
            cursor < cursor + CENTRAL_HEADER_BYTES,
            cursor + CENTRAL_HEADER_BYTES <= name_end,
            name_end <= name_end + extra_bytes,
            name_end + extra_bytes <= cursor + record_bytes,
            cursor + record_bytes <= directory_bytes,
            absolute_position + record_bytes <= MAX_STREAM_SIZE,
        ),
    )

    offset32, length32 = z3.BitVecs("offset32 length32", 32)
    counterexample(
        "baseline 32-bit central-directory end can wrap before being widened",
        [offset32 == (1 << 32) - 4, length32 == 8],
        z3.ZeroExt(1, offset32 + length32)
        == z3.ZeroExt(1, offset32) + z3.ZeroExt(1, length32),
    )

    for bits in (16, 32):
        value = z3.BitVec(f"value{bits}", bits)
        decoded = z3.BitVecVal(0, bits)
        for shift in range(0, bits, 8):
            byte = z3.Extract(shift + 7, shift, value)
            decoded |= z3.ZeroExt(bits - 8, byte) << shift
        prove(f"little-endian ZIP {bits}-bit write/read round trip", [], decoded == value)


def verify_tree():
    parent_key, component = z3.Strings("parent_key component")
    key = z3.If(parent_key == "", component, z3.Concat(parent_key, "/", component))
    last = z3.If(parent_key == "", -1, z3.Length(parent_key))
    suffix = z3.SubString(key, last + 1, z3.Length(key) - last - 1)
    parent = z3.If(last == -1, z3.StringVal(""), z3.SubString(key, 0, last))
    component_domain = [z3.Length(component) > 0, z3.Not(z3.Contains(component, "/"))]
    prove(
        "the joined folder key is reversible at its last separator",
        component_domain,
        z3.And(
            -1 <= last,
            last < z3.Length(key),
            z3.Implies(last >= 0, z3.SubString(key, last, 1) == "/"),
            parent == parent_key,
            suffix == component,
            z3.Not(z3.Contains(suffix, "/")),
        ),
    )

    pos, left, right, key_size = z3.Ints("pos left right key_size")
    separators = z3.Array("separators", z3.IntSort(), z3.BoolSort())

    def is_last(index):
        return z3.And(
            -1 <= index,
            index < key_size,
            z3.Implies(index >= 0, z3.Select(separators, index)),
            z3.ForAll(pos, z3.Implies(
                z3.And(index < pos, pos < key_size), z3.Not(z3.Select(separators, pos)))),
        )

    prove(
        "a folder key has at most one last separator or root sentinel",
        [key_size > 0, is_last(left), is_last(right)],
        left == right,
    )

    count, parent_index, existing = z3.Ints("count parent_index existing")
    parents = z3.Array("parents", z3.IntSort(), z3.IntSort())
    appended = z3.Store(parents, count, parent_index)
    prove(
        "indexed tree insertion preserves prior parent edges and decreases toward the root",
        [0 <= parent_index, parent_index < count, 0 <= existing, existing < count],
        z3.And(
            z3.Select(appended, count) == parent_index,
            z3.Select(appended, count) < count,
            z3.Select(appended, existing) == z3.Select(parents, existing),
        ),
    )


def verify_tar():
    size = z3.Int("tar_entry_bytes")
    pad = (TAR_BLOCK - size % TAR_BLOCK) % TAR_BLOCK
    prove(
        "TAR payload padding is shorter than a block and aligns the next header",
        [0 <= size, size <= MAX_U64],
        z3.And(0 <= pad, pad < TAR_BLOCK, (size + pad) % TAR_BLOCK == 0),
    )
    counterexample(
        "baseline TAR payload-plus-padding sum can exceed uint64",
        [size == MAX_U64],
        size + pad <= MAX_U64,
    )

    body, current, later = z3.Ints("pax_body_bytes pax_current_bytes pax_later_bytes")

    def record_length(estimate):
        # A positive uint64 value needs one digit plus one for each crossed power of ten.
        digits = 1 + z3.Sum([z3.If(estimate >= 10 ** k, 1, 0) for k in range(1, 20)])
        return body + digits

    prove(
        "PAX record length iteration is a monotone self-map of [body+1, body+20]",
        [3 <= body, body + 20 <= MAX_U64, body + 1 <= current, current <= later, later <= body + 20],
        z3.And(body + 1 <= record_length(current),
               record_length(current) <= record_length(later),
               record_length(later) <= body + 20),
    )

    limit, consumed, chunk = z3.Ints("preview_limit consumed chunk")
    kept = z3.If(consumed <= limit, consumed, limit)
    remaining = limit - kept
    take = z3.If(chunk <= remaining, chunk, remaining)
    total = consumed + chunk
    kept_next = z3.If(total <= limit, total, limit)
    prove(
        "TAR preview preserves the byte-prefix length and exact truncation at every step",
        [0 <= limit, limit <= MAX_U64, 0 <= consumed, 0 <= chunk, total <= MAX_U64],
        z3.And(
            0 <= remaining,
            0 <= take,
            take <= chunk,
            kept + take == kept_next,
            (z3.Or(consumed > limit, take < chunk)) == (total > limit),
        ),
    )
    old_capacity = (limit + 1 - kept) % (MAX_U64 + 1)
    old_take = z3.If(chunk <= old_capacity, chunk, old_capacity)
    counterexample(
        "baseline TAR preview loses a byte with SIZE_MAX on a 64-bit host",
        [limit == MAX_U64, consumed == 0, chunk == 1],
        old_take == take,
    )


def verify_hash_and_threads():
    buffered, chunk, total = z3.Ints("sha_buffered sha_chunk sha_total")
    available = SHA_BLOCK - buffered
    take = z3.If(chunk <= available, chunk, available)
    after = (buffered + take) % SHA_BLOCK
    prove(
        "SHA-256 update advances and leaves the buffer within one block",
        [0 <= buffered, buffered < SHA_BLOCK, 0 < chunk],
        z3.And(0 < take, take <= chunk, buffered + take <= SHA_BLOCK, 0 <= after, after < SHA_BLOCK),
    )
    after_marker = (buffered + 1) % SHA_BLOCK
    zeros = z3.If(after_marker <= 56, 56 - after_marker, 120 - after_marker)
    prove(
        "SHA-256 padding has the reserved trailer space for every buffer residue",
        [0 <= buffered, buffered < SHA_BLOCK],
        z3.And(0 <= zeros, zeros < SHA_BLOCK, (buffered + 1 + zeros + 8) % SHA_BLOCK == 0),
    )
    prove(
        "SHA-256 byte lengths below 2**61 fit in the 64-bit bit-length field",
        [0 <= total, total < (1 << 61)],
        total * 8 <= MAX_U64,
    )

    env, hardware = z3.Ints("worker_environment worker_hardware")
    count = z3.If(env > 0, z3.If(env <= 64, env, 64),
                  z3.If(hardware == 0, 1, z3.If(hardware <= 64, hardware, 64)))
    prove("worker thread count stays in [1,64]", [hardware >= 0], z3.And(1 <= count, count <= 64))


ROOT = Path(__file__).resolve().parents[2]
MAX_I64 = (1 << 63) - 1
MAX_USTAR_OCTAL11 = 8 ** 11 - 1


def require_source(relative, *snippets):
    """A model is evidence about the code only while the modelled text is still there."""
    text = (ROOT / relative).read_text(encoding="utf-8")
    for snippet in snippets:
        if snippet not in text:
            raise AssertionError(f"{relative}: modelled source changed, re-check the model: {snippet!r}")


def u64(name):
    return z3.BitVec(name, 64)


def verify_tar_reader():
    # tar_codec.cpp read_tar_stream: the pad and the two skips that replaced skip(entry_size + pad).
    require_source(
        "src/core/tar_codec.cpp",
        "const std::uint64_t pad = (kBlockSize - (entry_size % kBlockSize)) % kBlockSize;",
        "            skip_bytes(entry_size);\n            skip_bytes(pad);",
        "                n -= r;",
    )
    size = u64("entry_size")
    pad_bv = z3.URem(512 - z3.URem(size, 512), 512)
    exact_end = z3.ZeroExt(1, size) + z3.ZeroExt(1, pad_bv)  # 65 bits: cannot wrap
    prove(
        "TAR pad computed in uint64 is below a block and aligns size + pad in exact arithmetic",
        [],
        z3.And(z3.ULT(pad_bv, 512), z3.URem(exact_end, 512) == 0,
               z3.Implies(z3.URem(size, 512) == 0, pad_bv == 0)),
    )
    n, r, buf = u64("skip_remaining"), u64("skip_read"), u64("skip_buffer")
    prove(
        "TAR skip loop: a positive read no larger than the request strictly decreases n without wrapping",
        [n != 0, buf == 64 * 1024, z3.ULT(0, r), z3.ULE(r, n), z3.ULE(r, buf)],
        z3.And(z3.ULT(n - r, n), z3.ZeroExt(1, n - r) + z3.ZeroExt(1, r) == z3.ZeroExt(1, n)),
    )

    # parse_octal, base-256 branch, 12-byte field: the overflow check precedes each shift.
    require_source(
        "src/core/tar_codec.cpp",
        "if (val > (std::numeric_limits<std::uint64_t>::max() >> 8U)) return std::nullopt;",
        "val = (val << 8U) | static_cast<unsigned char>(src[i]);",
    )
    field = [z3.BitVec(f"b256_{i}", 8) for i in range(12)]
    val = z3.ZeroExt(56, field[0] & 0x7F)
    ok = z3.BoolVal(True)
    old = z3.ZeroExt(56, field[0] & 0x7F)
    for b in field[1:]:
        ok = z3.And(ok, z3.ULE(val, MAX_U64 >> 8))
        val = (val << 8) | z3.ZeroExt(56, b)
        old = (old << 8) | z3.ZeroExt(56, b)
    exact = z3.Concat(field[0] & 0x7F, *field[1:])  # the 96-bit field value, exactly
    prove(
        "base-256 field: accepted exactly when the value fits in 64 bits, and then equal to it",
        [],
        z3.And(ok == z3.ULE(exact, MAX_U64), z3.Implies(ok, z3.ZeroExt(32, val) == exact)),
    )
    counterexample(
        "baseline base-256 field kept the low 64 bits (2**64 parsed as 0)",
        [exact == 1 << 64],
        z3.ZeroExt(32, old) == exact,
    )

    # parse_pax_records framing guard.
    require_source(
        "src/core/tar_codec.cpp",
        "const std::size_t prefix = sp + 1 - pos;",
        "rec_len <= prefix ||\n            rec_len > payload.size() - pos ||",
        "        pos += rec_len;",
    )
    pos, sp, rec_len, size_bv = u64("pax_pos"), u64("pax_space"), u64("pax_rec_len"), u64("pax_size")
    frame = [z3.ULT(pos, size_bv), z3.ULE(pos, sp), z3.ULT(sp, size_bv)]
    prefix = sp + 1 - pos
    guard = z3.And(z3.UGT(rec_len, prefix), z3.ULE(rec_len, size_bv - pos))
    nxt = pos + rec_len
    prove(
        "PAX framing: an accepted record moves pos strictly forward, never past size, without wrapping",
        [*frame, guard],
        z3.And(z3.ULT(pos, nxt), z3.ULE(nxt, size_bv),
               z3.ZeroExt(1, pos) + z3.ZeroExt(1, rec_len) == z3.ZeroExt(1, nxt),
               z3.ULT(size_bv - nxt, size_bv - pos),  # ranking function size - pos decreases
               z3.ULT(0, prefix)),
    )
    # rec = payload.substr(sp + 1, rec_len - prefix - 1) and payload[pos + rec_len - 1]:
    # both stay inside the payload and the value slice ends just before the newline.
    last = pos + rec_len - 1
    prove(
        "PAX framing: the value slice and the newline index lie inside the payload",
        [*frame, guard],
        z3.And(sp + 1 + (rec_len - prefix - 1) == last, z3.ULT(last, size_bv), z3.ULE(sp + 1, last)),
    )
    old_guard = z3.And(rec_len != 0, z3.Not(z3.UGT(pos + rec_len, size_bv)))
    counterexample(
        "baseline PAX guard let pos + rec_len wrap back to or before pos (endless loop)",
        [*frame, old_guard, z3.ULE(size_bv, 16 * 1024 * 1024)],  # within the 16 MiB PAX limit
        z3.ULT(pos, pos + rec_len),
    )

    # Writer mtime and size: 11 octal digits via write_octal, parsed back by parse_octal.
    require_source(
        "src/core/tar_codec.cpp",
        "dst[pos] = static_cast<char>('0' + (value & 7U));",
        "val = (val << 3U) | static_cast<std::uint64_t>(src[i] - '0');",
        "mtime >= 0 && static_cast<std::uint64_t>(mtime) <= kMaxUstarOctal11;",
        "(mtime > 0 && static_cast<std::uint64_t>(mtime) > kMaxUstarOctal11);",
    )
    v = u64("octal_value")
    digits = [z3.LShR(v, 3 * k) & 7 for k in range(10, -1, -1)]  # field order, most significant first
    parsed = z3.BitVecVal(0, 64)
    for d in digits:
        parsed = (parsed << 3) | d
    prove(
        "ustar 11-digit octal write/parse round trip for every value below 8**11",
        [z3.ULE(v, MAX_USTAR_OCTAL11)],
        parsed == v,
    )
    counterexample(
        "baseline writer truncated an mtime of 8**11 to its low 11 octal digits",
        [v == MAX_USTAR_OCTAL11 + 1],
        parsed == v,
    )
    mtime = u64("mtime")
    fits = z3.And(mtime >= 0, z3.ULE(mtime, MAX_USTAR_OCTAL11))
    need_pax = z3.And(mtime > 0, z3.UGT(mtime, MAX_USTAR_OCTAL11))
    prove(
        "every positive mtime either fits the ustar field or forces a PAX mtime record",
        [mtime > 0],
        z3.Or(fits, need_pax),
    )

    # th.mode narrowing: TarWriter keeps only mode & 07777.
    require_source("src/core/tar_codec.cpp", "write_octal(hdr.data() + 100, 8, mode & 07777U);")
    m = u64("mode64")
    prove(
        "narrowing the parsed mode to 32 bits is invisible after the writer masks 07777",
        [],
        z3.Extract(31, 0, m) & 0o7777 == z3.Extract(31, 0, m & 0o7777),
    )


def verify_json_and_text():
    require_source(
        "include/archiver/utils.hpp",
        "v <= static_cast<std::uint64_t>(INT64_MAX) ? Storage(static_cast<std::int64_t>(v))",
    )
    v = u64("json_u64")
    prove(
        "JSON uint64 up to 2**63-1 has the same value read as int64 (sign bit clear)",
        [z3.ULE(v, MAX_I64)],
        v >= 0,
    )
    counterexample(
        "baseline JSON uint64 2**63 became a negative int64",
        [v == 1 << 63],
        v >= 0,
    )

    # preview_util.cpp utf8_sequence: lead table and second-byte ranges equal the definition.
    require_source(
        "src/core/preview_util.cpp",
        "if (b0 >= 0xC2U && b0 <= 0xDFU) return 2;",
        "if (b0 == 0xE0U) lo = 0xA0U;",
        "if (b0 == 0xEDU) hi = 0x9FU;",
        "if (b0 == 0xF0U) lo = 0x90U;",
        "if (b0 == 0xF4U) hi = 0x8FU;",
    )
    b = [z3.BitVec(f"utf8_{i}", 8) for i in range(4)]

    def cont(x):
        return x & 0xC0 == 0x80

    def in_range(x, lo, hi):
        return z3.And(z3.ULE(lo, x), z3.ULE(x, hi))

    lo = z3.If(b[0] == 0xE0, z3.BitVecVal(0xA0, 8), z3.If(b[0] == 0xF0, z3.BitVecVal(0x90, 8), z3.BitVecVal(0x80, 8)))
    hi = z3.If(b[0] == 0xED, z3.BitVecVal(0x9F, 8), z3.If(b[0] == 0xF4, z3.BitVecVal(0x8F, 8), z3.BitVecVal(0xBF, 8)))
    table = {
        2: z3.And(in_range(b[0], 0xC2, 0xDF), in_range(b[1], lo, hi)),
        3: z3.And(in_range(b[0], 0xE0, 0xEF), in_range(b[1], lo, hi), cont(b[2])),
        4: z3.And(in_range(b[0], 0xF0, 0xF4), in_range(b[1], lo, hi), cont(b[2]), cont(b[3])),
    }

    def cp32(x):
        return z3.ZeroExt(24, x)

    definition = {
        2: (b[0] & 0xE0 == 0xC0, (cp32(b[0] & 0x1F) << 6) | cp32(b[1] & 0x3F), 0x80),
        3: (b[0] & 0xF0 == 0xE0,
            (cp32(b[0] & 0x0F) << 12) | (cp32(b[1] & 0x3F) << 6) | cp32(b[2] & 0x3F), 0x800),
        4: (b[0] & 0xF8 == 0xF0,
            (cp32(b[0] & 0x07) << 18) | (cp32(b[1] & 0x3F) << 12) | (cp32(b[2] & 0x3F) << 6)
            | cp32(b[3] & 0x3F), 0x10000),
    }
    for n in (2, 3, 4):
        is_lead, cp, minimum = definition[n]
        well_formed = z3.And(is_lead, *[cont(b[k]) for k in range(1, n)], z3.UGE(cp, minimum),
                             z3.ULE(cp, 0x10FFFF), z3.Not(in_range(cp, 0xD800, 0xDFFF)))
        prove(f"UTF-8 scanner table accepts a {n}-byte sequence exactly when Unicode 3.9 does",
              [], table[n] == well_formed)

    require_source("src/core/preview_util.cpp",
                   "append_utf8(out, 0x10000U + ((static_cast<std::uint32_t>(u) - 0xD800U) << 10U) +")
    hi16, lo16 = z3.BitVec("utf16_high", 32), z3.BitVec("utf16_low", 32)
    hi16b, lo16b = z3.BitVec("utf16_high2", 32), z3.BitVec("utf16_low2", 32)
    pair = [in_range(hi16, 0xD800, 0xDBFF), in_range(lo16, 0xDC00, 0xDFFF),
            in_range(hi16b, 0xD800, 0xDBFF), in_range(lo16b, 0xDC00, 0xDFFF)]

    def combine(h, l):
        return 0x10000 + ((h - 0xD800) << 10) + (l - 0xDC00)

    prove(
        "UTF-16 surrogate pairs map injectively onto U+10000..U+10FFFF",
        pair,
        z3.And(in_range(combine(hi16, lo16), 0x10000, 0x10FFFF),
               z3.Implies(combine(hi16, lo16) == combine(hi16b, lo16b),
                          z3.And(hi16 == hi16b, lo16 == lo16b))),
    )


def verify_norm_entry_name():
    # types.hpp norm_entry_name: the leading loop strips "./" or "/" tokens until neither
    # starts the rest, then trailing '/' are popped. Model the state at loop exit.
    require_source(
        "include/archiver/types.hpp",
        "if (out.compare(lead, 2, \"./\") == 0) {\n            lead += 2;",
        "} else if (lead < out.size() && out[lead] == '/') {\n            lead += 1;",
        "while (!out.empty() && out.back() == '/') {\n        out.pop_back();",
    )
    x, lead, rest, core, tail = z3.Strings("norm_x norm_lead norm_rest norm_core norm_tail")
    tokens = z3.Star(z3.Union(z3.Re("./"), z3.Re("/")))
    exit_state = [
        z3.Not(z3.Contains(x, "\\")),
        x == z3.Concat(lead, rest), z3.InRe(lead, tokens),
        z3.Not(z3.PrefixOf("./", rest)), z3.Not(z3.PrefixOf("/", rest)),
        rest == z3.Concat(core, tail), z3.InRe(tail, z3.Star(z3.Re("/"))),
        z3.Not(z3.SuffixOf("/", core)),
    ]
    prove(
        "norm_entry_name output satisfies every loop exit condition, so a second call returns it unchanged",
        exit_state,
        z3.And(z3.Not(z3.PrefixOf("./", core)), z3.Not(z3.PrefixOf("/", core)),
               z3.Not(z3.SuffixOf("/", core)), z3.Not(z3.Contains(core, "\\"))),
    )


def verify_capability_tables(root):
    header = (root / "include/archiver/types.hpp").read_text(encoding="utf-8")
    body = header[header.index("constexpr bool can_create(Format fmt) noexcept {"):]
    body = body[:body.index("\n}\n")]
    true_part, false_part = body.split("return true;", 1)
    creatable = set(re.findall(r"case Format::(\w+):", true_part))
    not_creatable = set(re.findall(r"case Format::(\w+):", false_part))
    enum = header[header.index("enum class Format {"):]
    formats = re.findall(r"^\s*(\w+),", enum[:enum.index("};")], flags=re.M)
    require(creatable | not_creatable == set(formats) and not creatable & not_creatable,
            "can_create does not classify every Format exactly once")

    ops = (root / "src/core/archive_ops.cpp").read_text(encoding="utf-8")
    tar_family = set(re.findall(r"f == Format::(\w+)", re.search(
        r"bool is_tar_family\(Format f\) noexcept \{(.*?)\}", ops, flags=re.S)[1]))
    single = set(re.findall(r"f == Format::(\w+)", re.search(
        r"bool is_single_supported\(Format f\) noexcept \{(.*?)\}", ops, flags=re.S)[1]))
    create_body = ops[ops.index("void create("):ops.index("void add(")]
    require("opts.format == Format::Zip" in create_body and "is_single_supported(opts.format)" in create_body
            and "is_tar_family(opts.format)" in create_body, "create() dispatch changed")
    dispatched = {"Zip"} | tar_family | single
    codecs = (root / "src/core/codecs.cpp").read_text(encoding="utf-8")
    compress = codecs[codecs.index("std::vector<std::uint8_t> compress_stream("):]
    compress = set(re.findall(r"case Format::(\w+):", compress[:compress.index("default:")]))
    require(creatable == dispatched, f"can_create {sorted(creatable)} != create() encoders {sorted(dispatched)}")
    require((tar_family | single) <= compress, "create() dispatches a format compress_stream cannot encode")

    dialogs = (root / "src/gui/win32_dialogs.cpp").read_text(encoding="utf-8")
    gui_formats = set(re.findall(r"Format::(\w+),", dialogs[dialogs.index("Format::Zip,") - 200:
                                                             dialogs.index("Format::Zst,") + 20]))
    require(gui_formats <= creatable, f"GUI offers formats it cannot create: {sorted(gui_formats - creatable)}")
    writable = header[header.index("kWritableFormats = {"):]
    writable = set(re.findall(r"Format::(\w+)", writable[:writable.index("};")]))
    require(creatable <= writable, "a creatable format is not accepted as an output name")
    print(f"PASS finite table: can_create == create() encoders == {{{', '.join(sorted(creatable))}}}; "
          f"GUI list {len(gui_formats)} formats creatable")

    cli = (root / "src/cli/rarc_main.cpp").read_text(encoding="utf-8")
    compat = (root / "src/core/cli_compat.cpp").read_text(encoding="utf-8")
    value_options = set(re.findall(r'"(-[-\w]+)"', compat[compat.index("kValueOptions{"):
                                                           compat.index("};", compat.index("kValueOptions{"))]))
    used = set()
    for match in re.finditer(r'cl\.option\(i, "([-\w]+)"(?:, "([-\w]+)")?\)', cli):
        used.update(name for name in match.groups() if name)
    require(used and used <= value_options, f"rarc options missing from kValueOptions: {sorted(used - value_options)}")
    require('starts_with("-")' not in cli and "args[i] ==" not in cli,
            "rarc_main classifies an argument without cl.option()/cl.positional()")
    require("int _dowildcard = 0;" in cli, "rarc no longer disables MinGW argv globbing")
    print(f"PASS finite table: all {len(used)} rarc value options are verbatim in the normalizer, "
          "and every command reads args through the terminator-aware accessors")

    import xml.etree.ElementTree as ElementTree
    svgs = sorted((root / "assets/icons").rglob("*.svg"))
    for svg in svgs:
        require(ElementTree.parse(svg).getroot().tag.endswith("svg"), f"{svg.name} root is not svg")
    print(f"PASS finite table: {len(svgs)} bundled SVGs are well-formed XML (expat) with an svg root")


def require(condition, description):
    if not condition:
        raise AssertionError(description)


def verify_tables(root):
    header = (root / "include/archiver/types.hpp").read_text(encoding="utf-8")
    declaration = re.search(r"std::array<ExtMapping,\s*(\d+)>\s+kExtMappings\s*=\s*\{\{", header)
    require(declaration is not None, "archive suffix declaration missing")
    start = declaration.end()
    table = header[start:header.index("}};", start)]
    suffixes = re.findall(r'{\s*"([^"]+)",\s*Format::\w+}', table)
    require(0 < len(suffixes) == int(declaration[1]) == len(set(suffixes)),
            "archive suffix entries are missing or duplicated")
    for earlier, later in itertools.combinations(suffixes, 2):
        require(not later.endswith(earlier), f"suffix {earlier} hides {later}")
    print(f"PASS finite table: {len(suffixes)} archive suffixes preserve longest matching suffix")

    gui = root / "src/gui"
    assets = root / "assets/icons/default"
    manifest = json.loads((assets / "pack.json").read_text(encoding="utf-8"))
    catalog = re.findall(
        r'{IconId::(\w+),\s*"([a-z_]+)",\s*"([^"]+)",\s*(\d+)}',
        (gui / "icon_pack.cpp").read_text(encoding="utf-8"),
    )
    enum_text = (gui / "icon_pack.hpp").read_text(encoding="utf-8")
    enum_start = enum_text.index("enum class IconId : int {")
    enum_text = enum_text[enum_start:enum_text.index("Count", enum_start)]
    ids = re.findall(r"^\s*(\w+)\s*(?:= 0)?,", enum_text, flags=re.M)
    require(bool(ids) and ids == [entry[0] for entry in catalog], "catalog order disagrees with IconId")
    keys = {entry[1] for entry in catalog}
    require(len(keys) == len(catalog), "duplicate catalog keys")
    macros = {name: int(value) for name, value in re.findall(
        r"^#define\s+(\w+)\s+(\d+)",
        (gui / "resource_ids.hpp").read_text(encoding="utf-8"),
        flags=re.M,
    )}

    resources = {}
    for token, filename in re.findall(
        r'^\s*(\w+)\s+RCDATA\s+"@CMAKE_CURRENT_SOURCE_DIR@/assets/icons/default/([^"]+)"',
        (gui / "resources.rc.in").read_text(encoding="utf-8"),
        flags=re.M,
    ):
        resource_id = int(token) if token.isdigit() else macros[token]
        require(resource_id not in resources, f"duplicate icon resource ID {resource_id}")
        resources[resource_id] = filename
        require((assets / filename).is_file(), f"missing resource {filename}")
    require(resources[macros["IDR_SVG_PACK_MANIFEST"]] == "pack.json", "wrong embedded manifest")
    sizes = [int(size) for size in manifest["png_variants"]]
    require(set(sizes) == {16, 20, 24}, "unexpected optical PNG sizes")
    asset_maps = [manifest["icons"], manifest["pngs"], *manifest["png_variants"].values()]
    require(all(set(asset_map) == keys for asset_map in asset_maps), "manifest omits or invents a slot")
    require(len(resources) == len(catalog) * len(asset_maps) + 1, "missing or unexpected RCDATA resources")
    for index, (_, name, svg, svg_id) in enumerate(catalog):
        require(svg == manifest["icons"][name] == resources[int(svg_id)], f"SVG slot mismatch for {name}")
        require(manifest["pngs"][name] == resources[macros["IDR_PNG_APP"] + index],
                f"standard PNG slot mismatch for {name}")
        for size in sizes:
            filename = manifest["png_variants"][str(size)][name]
            require(filename == resources[macros[f"IDR_PNG{size}_APP"] + index],
                    f"{size}px PNG slot mismatch for {name}")
            png = (assets / filename).read_bytes()
            require(png[:16] == b"\x89PNG\r\n\x1a\n\x00\x00\x00\x0dIHDR"
                    and len(png) >= 24 and struct.unpack(">II", png[16:24]) == (size, size),
                    f"wrong PNG header or dimensions in {filename}")
    print(f"PASS finite table: {len(resources)} RCDATA mappings and {len(sizes) * len(catalog)} optical PNG headers")


def main():
    verify_zip()
    verify_tree()
    verify_tar()
    verify_tar_reader()
    verify_json_and_text()
    verify_norm_entry_name()
    verify_hash_and_threads()
    verify_tables(ROOT)
    verify_capability_tables(ROOT)


if __name__ == "__main__":
    main()
