"""Independent DMLK v1 interoperability/adversarial vectors (stdlib zlib only)."""
from hashlib import sha256
import json
import os
from pathlib import Path
import struct
import subprocess
import sys
from tempfile import TemporaryDirectory
import zlib

HEADER = struct.Struct('<4sII')
CHUNK = struct.Struct('<III')
ENTRY = struct.Struct('<HH16sQII')
FOOTER = struct.Struct('<4sIQQII')
DESCRIPTOR = struct.Struct('<32s32sQQII')


def require(value, message):
    if not value:
        raise AssertionError(message)


def invoke(binary, *args):
    result = subprocess.run([str(binary), *map(str, args)], capture_output=True, text=True, check=True)
    return [json.loads(line) for line in result.stdout.splitlines() if line.startswith('{')]


def frames(data):
    magic, version, count = struct.unpack_from('<4sIQ', data)
    require((magic, version) == (b'DMLF', 1), 'native fixture DMLF header')
    offset, rows = 16, []
    for _ in range(count):
        kind, reserved, length, identity = struct.unpack_from('<HHI16s', data, offset)
        require(reserved == 0, 'native fixture frame flags')
        rows.append((kind, identity, data[offset:offset + 24 + length]))
        offset += 24 + length
    require(offset == len(data), 'native fixture DMLF exact EOF')
    return rows


def encode(rows, *, compressed=False, chunk_rows=1, index_compressed=None):
    body, entries, chunks = bytearray(HEADER.pack(b'DMLK', 1, 0)), [], []
    for start in range(0, len(rows), chunk_rows):
        selected = rows[start:start + chunk_rows]
        raw = b''.join(row[2] for row in selected)
        stored = zlib.compress(raw, 6) if compressed else raw
        codec = int(compressed and len(stored) < len(raw))
        if not codec:
            stored = raw
        offset = len(body)
        body.extend(CHUNK.pack(len(stored), len(raw), codec) + stored)
        frame_offset = 0
        for kind, identity, frame in selected:
            entries.append((kind, 0, identity, offset, frame_offset, len(frame)))
            frame_offset += len(frame)
        chunks.append((offset, raw, stored, codec))
    decoded = b''.join(ENTRY.pack(*row) for row in sorted(entries, key=lambda row: (row[0], row[2])))
    if index_compressed is None:
        index_compressed = compressed
    stored = zlib.compress(decoded, 6) if index_compressed else decoded
    codec = int(index_compressed and len(stored) < len(decoded))
    if not codec:
        stored = decoded
    index_offset = len(body)
    tail = CHUNK.pack(codec, len(stored), len(rows)) + stored
    tail += FOOTER.pack(b'DMLK', 1, index_offset, len(tail) + 32, len(rows), len(chunks))
    return bytes(body) + tail


def inspect(data, expected_rows):
    require(HEADER.unpack_from(data) == (b'DMLK', 1, 0), 'native DMLK header')
    magic, version, index_offset, index_bytes, records, chunks = FOOTER.unpack_from(data, len(data) - 32)
    require((magic, version) == (b'DMLK', 1), 'native footer')
    require(index_bytes == len(data) - index_offset and records == len(expected_rows), 'native tail/count')
    decoded_chunks, offset = {}, 12
    codecs = []
    while offset < index_offset:
        stored_len, raw_len, codec = CHUNK.unpack_from(data, offset)
        payload = data[offset + 12:offset + 12 + stored_len]
        if codec:
            decoder = zlib.decompressobj()
            raw = decoder.decompress(payload)
            require(decoder.eof and not decoder.unused_data and not decoder.unconsumed_tail,
                    'native chunk is exactly one RFC1950 stream')
            require(stored_len < raw_len, 'native compression saves bytes')
        else:
            raw = payload
        require(len(raw) == raw_len, 'native raw length')
        decoded_chunks[offset] = raw
        codecs.append(codec)
        offset += 12 + stored_len
    require(offset == index_offset and len(decoded_chunks) == chunks, 'native chunks exact boundary')
    codec, stored_len, count = CHUNK.unpack_from(data, index_offset)
    payload = data[index_offset + 12:-32]
    require(len(payload) == stored_len and count == records, 'native index header')
    if codec:
        decoder = zlib.decompressobj()
        decoded = decoder.decompress(payload)
        require(decoder.eof and not decoder.unused_data, 'native index RFC1950 EOF')
        require(stored_len < len(decoded), 'native index compression saves bytes')
    else:
        decoded = payload
    require(len(decoded) == 36 * records, 'native index decoded size')
    actual = []
    keys = []
    for i in range(records):
        kind, reserved, identity, chunk, start, length = ENTRY.unpack_from(decoded, i * 36)
        require(reserved == 0 and chunk in decoded_chunks, 'native index fields')
        frame = decoded_chunks[chunk][start:start + length]
        require(len(frame) == length and length == 24 + struct.unpack_from('<I', frame, 4)[0], 'native complete frame')
        require(struct.unpack_from('<H', frame)[0] == kind and frame[8:24] == identity, 'native typed index')
        keys.append((kind, identity))
        actual.append((kind, identity, frame))
    require(keys == sorted(set(keys)), 'native sorted unique copied index')
    require(sorted(actual) == sorted(expected_rows), 'native-to-Python exact frame bytes')
    return codecs, codec


def run(binary, fault_binary=None, reduced_binary=None, bounds_binary=None):
    binary = Path(binary).resolve()
    checks = 0
    with TemporaryDirectory(prefix='pack-vectors-', dir=binary.parent) as temporary:
        root = Path(temporary)
        fixture = root / 'graph.frames'
        require(invoke(binary, 'operands')[0]['operands'] == 10, 'native operand/alias contracts')
        invoke(binary, 'graph', fixture)
        original = fixture.read_bytes()
        rows = frames(original)
        pack, tail, descriptor = root / 'pack', root / 'tail.idx', root / 'descriptor'

        def install(data, *, info=None):
            pack.write_bytes(data)
            if info is None:
                if len(data) >= 32:
                    _, _, offset, _, records, chunks = FOOTER.unpack_from(data, len(data) - 32)
                else:
                    offset, records, chunks = 12, 1, 1
                info = (sha256(data).digest(), sha256(data[offset:]).digest(), len(data), offset, records, chunks)
            descriptor.write_bytes(DESCRIPTOR.pack(*info))
            tail.write_bytes(data[info[3]:])
            return info

        def validate(data, accepted=False, *, info=None, expected_code=None, index=False):
            nonlocal checks
            install(data, info=info)
            result = invoke(binary, 'index' if index else 'validate', tail if index else pack, descriptor, root)[0]
            require((result['code'] == 'ok') == accepted, f"{'index' if index else 'body'} expected {accepted}, got {result}")
            if expected_code:
                require(result['code'] == expected_code, f'expected {expected_code}, got {result}')
            checks += 1
            return result

        # Native -> independent Python; native build must preserve source and use fresh output.
        built = root / 'built.pack'
        result = invoke(binary, 'build', fixture, built, root)[0]
        require(result['code'] == 'ok', f'native build: {result}')
        native = built.read_bytes()
        inspect(native, rows)
        require(result['sha256'] == sha256(native).hexdigest(), 'whole SHA independently computed')
        require(result['index_sha256'] == sha256(native[result['index_offset']:]).hexdigest(), 'tail SHA independently computed')
        require(fixture.read_bytes() == original, 'build leaves source unchanged')
        require(invoke(binary, 'build', fixture, built, root)[0]['code'] != 'ok', 'exclusive output rejects occupied path')
        require(built.read_bytes() == native, 'exclusive failure preserves unrelated output')
        validate(native, True)
        validate(native, True, index=True)
        installed = root / 'installed.pack'
        require(invoke(binary, 'install', built, installed, descriptor, root)[0]['code'] == 'ok', 'verified no-replace pack install')
        require(installed.read_bytes() == native, 'installed exact whole bytes')
        require(invoke(binary, 'install', built, installed, descriptor, root)[0]['code'] == 'ok', 'verified existing destination reuse')
        installed.write_bytes(b'occupied')
        require(invoke(binary, 'install', built, installed, descriptor, root)[0]['code'] == 'integrity_error', 'occupied malformed destination rejects')
        require(installed.read_bytes() == b'occupied', 'never overwrite existing destination')
        installed.unlink()
        changed_source = root / 'changed-source.pack'
        changed_source.write_bytes(native[:-1] + bytes([native[-1] ^ 1]))
        require(invoke(binary, 'install', changed_source, installed, descriptor, root)[0]['code'] == 'integrity_error', 'copied SHA is independently checked')
        require(not installed.exists() and not list(root.glob('installed.pack.tmp.*')), 'failed install removes only owned temporary')
        linked = root / 'install-linked.pack'
        if os.name != 'nt':
            linked.symlink_to(built)
            require(invoke(binary, 'install', linked, installed, descriptor, root)[0]['code'] == 'integrity_error', 'no-follow source rejects symlink')
            linked.unlink()
            installed.symlink_to(built)
            require(invoke(binary, 'install', built, installed, descriptor, root)[0]['code'] == 'integrity_error', 'no-follow destination rejects symlink')
            installed.unlink()
        os.link(built, linked)
        require(invoke(binary, 'install', linked, installed, descriptor, root)[0]['code'] == 'integrity_error', 'single-link source required')
        linked.unlink()
        os.link(built, installed)
        require(invoke(binary, 'install', built, installed, descriptor, root)[0]['code'] == 'integrity_error', 'single-link existing destination required')
        installed.unlink()
        require(built.read_bytes() == native and not installed.exists(), 'link controls preserve unrelated source bytes')
        shared = Path('/dev/shm')
        if shared.is_dir() and shared.stat().st_dev != root.stat().st_dev:
            with TemporaryDirectory(prefix='dml-pack-cross-fs-', dir=shared) as cross:
                destination = Path(cross) / 'installed.pack'
                require(invoke(binary, 'install', built, destination, descriptor, root)[0]['code'] == 'ok', 'cross-filesystem verified install')
                require(destination.read_bytes() == native, 'cross-filesystem exact bytes')
            print('Cross-filesystem pack installation: passed')
        else:
            print('Cross-filesystem pack installation: not run (no second filesystem)')

        # Python -> native: raw/compressed chunks and independently selected index codec.
        for chunk_codec in (False, True):
            for index_codec in (False, True):
                data = encode(rows, compressed=chunk_codec, chunk_rows=3, index_compressed=index_codec)
                validate(data, True)
                validate(data, True, index=True)
        # External dependencies are permitted; a subset is not a complete closure certificate.
        subset = rows[5:]
        validate(encode(subset, compressed=True, chunk_rows=1), True)
        external_source = root / 'external.frames'
        external_source.write_bytes(struct.pack('<4sIQ', b'DMLF', 1, len(subset)) + b''.join(row[2] for row in subset))
        require(invoke(binary, 'build', external_source, root / 'external.pack', root)[0]['code'] == 'ok',
                'native build permits external dependencies')
        minimal = encode(rows[:1])
        good_info = install(minimal)
        for end in range(len(minimal)):
            validate(minimal[:end], info=good_info)
        # Every header/footer scalar class; recompute descriptors to get beyond SHA checks.
        data = encode(rows, chunk_rows=3)
        index_offset = FOOTER.unpack_from(data, len(data) - 32)[2]
        for offset, value, width in ((0, 0, 4), (4, 2, 4), (8, 1, 4),
                                     (12, 0, 4), (16, 0, 4), (20, 7, 4),
                                     (index_offset, 7, 4), (index_offset + 4, 0, 4),
                                     (index_offset + 8, 0xffffffff, 4),
                                     (len(data) - 32, 0, 4), (len(data) - 28, 2, 4),
                                     (len(data) - 24, (1 << 64) - 1, 8),
                                     (len(data) - 16, (1 << 64) - 1, 8),
                                     (len(data) - 8, 0, 4), (len(data) - 4, 0, 4)):
            altered = bytearray(data)
            altered[offset:offset + width] = value.to_bytes(width, 'little')
            validate(bytes(altered))
        # Index syntax: ordering, duplicate IDs, reserved/type, arithmetic, frame bounds/alias/omission.
        entry_offset = index_offset + 12
        for field, value, width in ((0, 1, 2), (2, 1, 2), (20, (1 << 64) - 1, 8),
                                    (20, 0, 8), (28, 0xffffffff, 4), (28, 1, 4),
                                    (32, 0xffffffff, 4), (32, 44, 4)):
            altered = bytearray(data)
            altered[entry_offset + field:entry_offset + field + width] = value.to_bytes(width, 'little')
            validate(bytes(altered))
        altered = bytearray(data)
        altered[entry_offset + 36:entry_offset + 72] = altered[entry_offset:entry_offset + 36]
        validate(bytes(altered))
        altered = bytearray(data)
        altered[entry_offset:entry_offset + 36], altered[entry_offset + 36:entry_offset + 72] = \
            altered[entry_offset + 36:entry_offset + 72], altered[entry_offset:entry_offset + 36]
        validate(bytes(altered))
        # Correctly hashed index is insufficient to certify frame bytes or dependency order.
        forward = [rows[3], *rows[:3], *rows[4:]]
        validate(encode(forward))
        validate(encode([*rows, rows[0]]))
        wrong_error_source = root / 'wrong-error.frames'
        invoke(binary, 'bad-error', wrong_error_source)
        validate(encode(frames(wrong_error_source.read_bytes())))
        require(invoke(binary, 'build', wrong_error_source, root / 'wrong-error.pack', root)[0]['code'] != 'ok',
                'native build rejects wrong ERROR target')
        mismatched = bytearray(rows[0][2])
        struct.pack_into('<H', mismatched, 0, 3)
        validate(encode([(3, rows[0][1], bytes(mismatched)), *rows[1:]]))
        altered = bytearray(data)
        altered[24 + 24] ^= 1  # packed native header, not descriptor hash
        validate(bytes(altered))
        # Independently encoded invalid RFC1950 cases: gzip/raw/dictionary/concatenation/trailing/bad Adler/no EOF.
        raw = b''.join(row[2] for row in rows)
        streams = [zlib.compress(raw) + zlib.compress(raw), zlib.compress(raw) + b'garbage',
                   zlib.compress(raw)[:-1], zlib.compress(raw)[:-1] + bytes([zlib.compress(raw)[-1] ^ 1]),
                   zlib.compress(raw, wbits=-15), zlib.compress(raw, wbits=31)]
        dictionary = zlib.compressobj(zdict=b'DML1 dictionary')
        streams.append(dictionary.compress(raw) + dictionary.flush())
        for stream in streams:
            # Rebase the index to body size, retaining exact otherwise-valid frame references.
            body = HEADER.pack(b'DMLK', 1, 0) + CHUNK.pack(len(stream), len(raw), 1) + stream
            index_raw = b''.join(ENTRY.pack(kind, 0, identity, 12, sum(len(r[2]) for r in rows[:i]), len(frame))
                                 for i, (kind, identity, frame) in sorted(enumerate(rows), key=lambda item: (item[1][0], item[1][1])))
            tail_raw = CHUNK.pack(0, len(index_raw), len(rows)) + index_raw
            bad = body + tail_raw + FOOTER.pack(b'DMLK', 1, len(body), len(tail_raw) + 32, len(rows), 1)
            validate(bad)
        # Apply the same malformed stream family to the index, not only chunk decoding.
        body = encode(rows)[:index_offset]
        index_raw = data[index_offset + 12:-32]
        bad_indexes = [zlib.compress(index_raw) + zlib.compress(index_raw), zlib.compress(index_raw) + b'x',
                       zlib.compress(index_raw)[:-1], zlib.compress(index_raw, wbits=-15),
                       zlib.compress(index_raw, wbits=31)]
        dictionary = zlib.compressobj(zdict=b'index dictionary')
        bad_indexes.append(dictionary.compress(index_raw) + dictionary.flush())
        adler = bytearray(zlib.compress(index_raw)); adler[-1] ^= 1; bad_indexes.append(bytes(adler))
        for stream in bad_indexes:
            malformed_tail = CHUNK.pack(1, len(stream), len(rows)) + stream
            malformed_tail += FOOTER.pack(b'DMLK', 1, len(body), len(malformed_tail) + 32, len(rows), len(rows))
            validate(body + malformed_tail, index=True)
        # Descriptor limits are checked before multiplication, allocation, file I/O or scratch insertion.
        good = install(data)
        for records in ((64 << 20) // 36 + 1, 0xffffffff):
            oversized = (*good[:4], records, 1)
            validate(data, info=oversized, expected_code='invalid_bounds', index=True)
        for tail_bytes in ((64 << 20), (64 << 20) + 1):
            bounded = (good[0], good[1], 12 + tail_bytes, 12, 1, 1)
            response = validate(data, info=bounded, index=True)
            require((response['code'] == 'invalid_bounds') == (tail_bytes > 64 << 20), 'tail maximum/+1 checked')
        if bounds_binary:
            bounded_data = encode(rows[:12])
            install(bounded_data)
            require(invoke(bounds_binary, 'index', tail, descriptor, root)[0]['code'] == 'ok',
                    'exact reduced decoded-index and tail maxima accepted')
            install(encode(rows[:13]))
            require(invoke(bounds_binary, 'index', tail, descriptor, root)[0]['code'] == 'invalid_bounds',
                    'reduced decoded-index entry boundary+1 rejected')
            info = install(bounded_data)
            over_tail = (*info[:2], info[2] + 1, info[3], info[4], info[5])
            descriptor.write_bytes(DESCRIPTOR.pack(*over_tail))
            require(invoke(bounds_binary, 'index', tail, descriptor, root)[0]['code'] == 'invalid_bounds',
                    'reduced tail byte boundary+1 rejected')
            checks += 3
        # Large offsets remain 64-bit even for a tail-only cache; descriptor max+1 rejects first.
        large_offset = (1 << 31) - 80
        large_index = ENTRY.pack(rows[0][0], 0, rows[0][1], large_offset - 12, 0, len(rows[0][2]))
        large_tail = CHUNK.pack(0, 36, 1) + large_index + FOOTER.pack(b'DMLK', 1, large_offset, 80, 1, 1)
        tail.write_bytes(large_tail)
        descriptor.write_bytes(DESCRIPTOR.pack(bytes(32), sha256(large_tail).digest(), 1 << 31, large_offset, 1, 0))
        require(invoke(binary, 'index', tail, descriptor, root)[0]['code'] == 'ok', '64-bit index offsets near pack ceiling')
        descriptor.write_bytes(DESCRIPTOR.pack(bytes(32), sha256(large_tail).digest(), (1 << 31) + 1, large_offset, 1, 0))
        require(invoke(binary, 'index', tail, descriptor, root)[0]['code'] == 'invalid_bounds', '2-GiB pack ceiling+1')
        checks += 2
        # Zip bomb: advertised tiny raw_len is enforced during inflate, never attacker-output allocation.
        bomb = zlib.compress(b'X' * (32 << 20), 6)
        body = HEADER.pack(b'DMLK', 1, 0) + CHUNK.pack(len(bomb), 44, 1) + bomb
        index_raw = ENTRY.pack(rows[0][0], 0, rows[0][1], 12, 0, len(rows[0][2]))
        index_tail = CHUNK.pack(0, 36, 1) + index_raw
        validate(body + index_tail + FOOTER.pack(b'DMLK', 1, len(body), len(index_tail) + 32, 1, 1))
        # Missing/corrupt/default/override cache never trusted; verified replacement stays exact bytes.
        install(native)
        for override in ('-', root / 'override'):
            if override != '-':
                override.mkdir()
            args = (override, descriptor, root, tail)
            require(not invoke(binary, 'cache', 'open', *args)[1]['found'], 'missing cache is a miss')
            require(invoke(binary, 'cache', 'store', *args)[0]['code'] == 'ok', 'native verified cache install')
            response = invoke(binary, 'cache', 'open', *args)
            require(response[0]['code'] == 'ok' and response[1]['found'] and response[2]['rows'] == len(rows), 'verified cache hit')
            directory = root / '.dml-pack-cache' if override == '-' else override
            cached = directory / (sha256(native).hexdigest() + '.idx')
            require(cached.read_bytes() == tail.read_bytes(), 'cache stores exact tail')
            cached.write_bytes(b'corrupt')
            require(not invoke(binary, 'cache', 'open', *args)[1]['found'], 'corrupt cache is a miss')
            require(invoke(binary, 'cache', 'store', *args)[0]['code'] == 'ok', 'atomic corrupt replacement')
            require(cached.read_bytes() == tail.read_bytes(), 'replacement exact bytes')
            checks += 5
        # Invalid build files and exact singleton maximum/+1; large singleton must stay raw.
        for content in (b'', b'DMLF' + struct.pack('<IQ', 1, 0), original + b'x',
                        original[:8] + struct.pack('<Q', 0xffffffffffffffff) + original[16:]):
            fixture.write_bytes(content)
            output = root / 'invalid-output'
            require(invoke(binary, 'build', fixture, output, root)[0]['code'] != 'ok', 'invalid build input')
            require(not output.exists(), 'failed owned build removes output')
            checks += 1
        fixture.write_bytes(original)
        for size in ((1 << 20) - 1, 1 << 20, 16 << 20, (16 << 20) + 1):
            large_source = root / f'large-{size}.frames'
            invoke(binary, 'emit', large_source, 1, size, 0)
            output = root / f'large-{size}.pack'
            response = invoke(binary, 'build', large_source, output, root)[0]
            require((response['code'] == 'ok') == (size <= 16 << 20), f'max record bound: {response}')
            if size <= 16 << 20:
                codecs, _ = inspect(output.read_bytes(), frames(large_source.read_bytes()))
                if size >= 1 << 20:
                    require(codecs == [0], 'large singleton raw')
                validate(output.read_bytes(), True)
            checks += 1
        mixed = root / 'mixed-large.frames'
        invoke(binary, 'emit', mixed, 2, 1 << 20, 0)
        require(invoke(binary, 'build', mixed, root / 'mixed.pack', root)[0]['code'] != 'ok', 'large singleton pack policy')
        # Exact 16-MiB small-pack decoded frame total, then one frame over the fixed policy bound.
        for count in (256, 257):
            source = root / f'small-total-{count}.frames'
            invoke(binary, 'emit', source, count, 65512, 0)
            output = root / f'small-total-{count}.pack'
            response = invoke(binary, 'build', source, output, root)[0]
            require((response['code'] == 'ok') == (count == 256), f'small pack aggregate bound: {response}')
            if count == 256:
                validate(output.read_bytes(), True)
            else:
                require(not output.exists(), 'oversize small pack removed')
            checks += 1
        # Native mixed compression uses raw random chunks and level-6 compressible chunks in one pack.
        mixed_sources = []
        for random in (0, 1):
            source = root / f'mixed-{random}.frames'
            invoke(binary, 'emit', source, 1, 256 << 10, random)
            mixed_sources.extend(frames(source.read_bytes()))
        mixed_source = root / 'mixed-codecs.frames'
        mixed_source.write_bytes(struct.pack('<4sIQ', b'DMLF', 1, 2) + b''.join(row[2] for row in mixed_sources))
        mixed_pack = root / 'mixed-codecs.pack'
        require(invoke(binary, 'build', mixed_source, mixed_pack, root)[0]['code'] == 'ok', 'native mixed-codec build')
        codecs, _ = inspect(mixed_pack.read_bytes(), mixed_sources)
        require(set(codecs) == {0, 1}, f'mixed raw/compressed native chunks: {codecs}')
        validate(mixed_pack.read_bytes(), True)
        # Streaming many-small/chunk-crossing and native mixed compression decisions.
        many = root / 'many.frames'
        invoke(binary, 'emit', many, 1200, 1024, 0)
        output = root / 'many.pack'
        require(invoke(binary, 'build', many, output, root)[0]['code'] == 'ok', 'many-small streaming build')
        codecs, _ = inspect(output.read_bytes(), frames(many.read_bytes()))
        require(len(codecs) > 1 and 1 in codecs, 'multi-chunk compressed output')
        validate(output.read_bytes(), True)
        if reduced_binary:
            install(output.read_bytes())
            response = invoke(reduced_binary, 'validate', pack, descriptor, root)[0]
            require(response['code'] == 'resource_error', f'fixed scratch map exhaustion: {response}')
        if fault_binary:
            install(native)
            response = invoke(fault_binary, 'faults', fixture, pack, tail, descriptor, root)[0]
            require(response['fault_hits'] > 0 and response['rejected'] > 0, 'fault campaign exercised')
            print(json.dumps(response, sort_keys=True))
        print(json.dumps({'checks': checks, 'native_sha256': sha256(native).hexdigest(),
                          'frames_sha256': sha256(original).hexdigest()}, sort_keys=True))
    print('DMLK independent RFC1950/vector/cache/resource checks: passed')


if __name__ == '__main__':
    run(*sys.argv[1:])
