#!/usr/bin/env python3
"""按 MCAP v0 规范核验黑匣子摘要和通道计数，压缩块无需安装解码包。"""

import argparse
from pathlib import Path
import struct
import zlib

MAGIC = b"\x89MCAP0\r\n"


def check(ok, detail):
    # 不用 assert，避免 python -O 静默关闭验收门禁。
    if not ok:
        raise ValueError(detail)


class Reader:
    """限制每次读取的边界，防止损坏的长度字段吞掉下一条记录。"""

    def __init__(self, data):
        self.data = memoryview(data)
        self.pos = 0

    def take(self, size):
        start = self.pos
        self.pos += size
        check(self.pos <= len(self.data), "记录截断或长度越界")
        return self.data[start:self.pos]

    def fields(self, fmt):
        # 规范使用小端紧凑布局，不能按本机结构体的对齐方式读取。
        layout = struct.Struct("<" + fmt)
        return layout.unpack(self.take(layout.size))

    def blob(self):
        return self.take(self.fields("I")[0])

    def string(self):
        return bytes(self.blob()).decode("utf-8")

    def mapping(self, numeric=False):
        # Map 前缀是字节数，误作元素数会越过统计段。
        entries = Reader(self.blob())
        result = {}
        while entries.pos < len(entries.data):
            key, value = (entries.fields("HQ") if numeric else
                          (entries.string(), entries.string()))
            check(key not in result, "重复映射键")
            result[key] = value
        return result


def verify(path, minimum, expected):
    data = path.read_bytes()
    check(data.startswith(MAGIC) and data.endswith(MAGIC), "首尾魔数缺失")
    # Footer 固定占 9+20 字节。先定位摘要，防止把数据区伪造的统计当真。
    footer = len(data) - 8 - 29
    check(footer >= 8, "文件太短")
    op, size, summary, offsets, crc = struct.unpack_from("<BQQQI", data, footer)
    check((op, size) == (2, 20) and 8 < summary < footer, "缺少 Footer 或 Summary")
    check(not offsets or summary <= offsets < footer, "摘要索引越界")
    if crc:
        check(zlib.crc32(data[summary:footer+25]) == crc, "摘要 CRC 错误")

    stream = Reader(data[:footer])
    stream.take(8)
    schemas, channels, meta = {}, {}, {}
    stats = None
    chunks = []
    ended = False
    while stream.pos < footer:
        start = stream.pos
        op, size = stream.fields("BQ")
        record = Reader(stream.take(size))
        check(start != 8 or op == 1, "缺少 Header")
        check((start >= summary) == ended, "数据段与摘要边界错误")
        if op == 1:
            check(start == 8, "重复 Header")
            record.string()
            record.string()
        elif op == 15:
            # 数据区校验和可选，存在时也覆盖压缩载荷，防止仅凭尾魔数放行。
            check(stream.pos == summary, "DataEnd 位置错误")
            checksum, = record.fields("I")
            check(not checksum or checksum == zlib.crc32(data[:start]), "数据 CRC 错误")
            ended = True
        elif op == 6:
            begin, end, raw_size, _ = record.fields("QQQI")
            codec = record.string()
            packed, = record.fields("Q")
            record.take(packed)
            check(not ended and codec in ("", "zstd", "lz4"), "Chunk 压缩类型或位置错误")
            check(packed and raw_size and begin <= end, "Chunk 长度或时间错误")
            check(codec or packed == raw_size, "未压缩块长度不符")
            chunks.append((begin, end, codec or "none"))
        elif op == 12:
            check(not ended, "Metadata 位置错误")
            name = record.string()
            values = record.mapping()
            if name == "robolink":
                meta = values
        elif op == 3 and ended:
            # 从摘要的重复定义恢复压缩块内的类型和主题关联。
            sid, = record.fields("H")
            name, encoding, schema = record.string(), record.string(), record.blob()
            check(sid and name and encoding and schema and sid not in schemas, "Schema 无效")
            schemas[sid] = name
        elif op == 4 and ended:
            cid, sid = record.fields("HH")
            topic, encoding = record.string(), record.string()
            record.mapping()
            check(cid not in channels and encoding, "Channel 无效")
            channels[cid] = (topic, sid)
        elif op == 11:
            check(ended and stats is None, "Statistics 重复或位置错误")
            stats = record.fields("QHIIIIQQ")
            counts = record.mapping(numeric=True)
        else:
            # 索引及扩展记录按声明长度跳过，不在压缩字节中搜索主题字符串。
            continue
        check(record.pos == size, f"记录 {op:#x} 长度不符")

    check(stats is not None, "缺少 Statistics")
    total, ns, nc, _, _, nk, first, last = stats
    check((ns, nc, nk) == (len(schemas), len(channels), len(chunks)), "摘要数量不符")
    check(chunks and first == min(c[0] for c in chunks)
          and last == max(c[1] for c in chunks), "统计时间与 Chunk 不符")
    check(set(counts) <= set(channels) and sum(counts.values()) == total, "通道计数不符")
    topics = {}
    for cid, (topic, sid) in channels.items():
        check(sid in schemas, f"{topic} 缺少 Schema")
        topics[topic] = topics.get(topic, 0) + counts.get(cid, 0)
    # 一份现场只有一条故障事件，不能把它混入遥测帧数。
    reason = meta.get("trigger_reason")
    samples = int(meta.get("sample_count", "-1"))
    check(reason and (expected is None or reason == expected), f"触发原因不符 {reason}")
    check(topics.get("/robolink/telemetry") == samples and
          topics.get("/robolink/fault_event") == 1, "主题缺失或样本数不符")
    check(total >= minimum, f"消息不足 {total} < {minimum}")
    print(f"通过 trigger_reason={reason} sample_count={samples} message_count={total} "
          f"schema_count={ns} channel_count={nc} chunk_count={nk} "
          f"compression={','.join(sorted({c[2] for c in chunks}))} "
          f"message_start_time={first} message_end_time={last} span_ms={(last-first)/1e6:.3f}")


if __name__ == "__main__":
    # 参数错误和文件错误都以非零状态返回，让演习脚本能立即失败。
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("file", type=Path)
    parser.add_argument("--min-messages", type=int, default=0)
    parser.add_argument("--expect-reason")
    args = parser.parse_args()
    try:
        verify(args.file, args.min_messages, args.expect_reason)
    except (OSError, ValueError, struct.error) as exc:
        parser.error(str(exc))
