"""Independent rosbag2 CLI playback oracle for exported Core MCAP evidence.

Run in a sourced Humble/Jazzy environment. The recorder test exports only files
read through DataService; this probe uses rclpy and rosbag2, not RoDAQ code.
"""

import argparse
import json
import subprocess
import time
from pathlib import Path

import rclpy
from rclpy.qos import DurabilityPolicy, QoSProfile, ReliabilityPolicy
from rosidl_runtime_py.utilities import get_message


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("bag", type=Path)
    parser.add_argument("--expected-count", type=int)
    parser.add_argument("--topic", default="/rodaq_test_0")
    parser.add_argument("--payload-prefix")
    parser.add_argument("--remap-topic")
    parser.add_argument("--report", type=Path, required=True)
    parser.add_argument("--timeout", type=float, default=20)
    parser.add_argument("--message-type", default="std_msgs/msg/String")
    args = parser.parse_args()
    expected_payloads = None
    if args.payload_prefix is not None:
        import rosbag2_py
        from rclpy.serialization import deserialize_message
        reader = rosbag2_py.SequentialReader()
        reader.open(rosbag2_py.StorageOptions(uri=str(args.bag.resolve()), storage_id="mcap"),
                    rosbag2_py.ConverterOptions("cdr", "cdr"))
        expected_payloads = []
        while reader.has_next():
            topic, raw, _ = reader.read_next()
            if topic == args.topic:
                payload = deserialize_message(raw, get_message(args.message_type)).data
                if not payload.startswith(args.payload_prefix):
                    raise RuntimeError(f"Unexpected recorded payload on {topic}")
                expected_payloads.append(payload)
                if len(expected_payloads) > 10000:
                    raise RuntimeError("Playback probe exceeded bounded sample count")
        if args.expected_count is not None and args.expected_count != len(expected_payloads):
            raise RuntimeError("Expected count differs from independent reader")
        args.expected_count = len(expected_payloads)
    if args.expected_count is None or not 1 <= args.expected_count <= 10000 or not 1 <= args.timeout <= 120:
        parser.error("probe requires bounded positive count and timeout")

    rclpy.init()
    node = rclpy.create_node("rodaq_playback_oracle")
    count = 0
    invalid = 0
    observed = []

    def received(message):
        nonlocal count, invalid
        count += 1
        if expected_payloads is None:
            invalid += message.data != "hello"
        else:
            if len(observed) < 10001:
                observed.append(message.data)
            invalid += not message.data.startswith(args.payload_prefix)

    node.create_subscription(
        get_message(args.message_type),
        args.remap_topic or args.topic,
        received,
        QoSProfile(
            depth=100,
            reliability=ReliabilityPolicy.BEST_EFFORT,
            durability=DurabilityPolicy.VOLATILE,
        ),
    )
    process = None
    try:
        with args.report.with_suffix(".play.log").open("w") as output:
            process = subprocess.Popen(
                [
                    "ros2", "bag", "play", "-s", "mcap", str(args.bag.resolve()),
                    "--delay", "1", "--disable-keyboard-controls",
                    *(["--topics", args.topic] if args.payload_prefix is not None else []),
                    *(["--remap", f"{args.topic}:={args.remap_topic}"] if args.remap_topic else []),
                ],
                stdin=subprocess.DEVNULL,
                stdout=output,
                stderr=subprocess.STDOUT,
            )
            end = time.monotonic() + args.timeout
            while process.poll() is None and time.monotonic() < end:
                rclpy.spin_once(node, timeout_sec=0.05)
            if process.poll() is None:
                raise TimeoutError("rosbag2 playback exceeded probe budget")
            drain = time.monotonic() + 0.5
            while time.monotonic() < drain:
                rclpy.spin_once(node, timeout_sec=0.05)
            report = {
                "bag": str(args.bag.resolve()),
                "expected_count": args.expected_count,
                "message_type": args.message_type,
                "received_count": count,
                "invalid_payload_count": invalid,
                "player_exit_code": process.returncode,
                "exact_payload_match": expected_payloads is None or observed == expected_payloads,
            }
            args.report.write_text(json.dumps(report, indent=2) + "\n")
            if process.returncode != 0 or count != args.expected_count or invalid or not report["exact_payload_match"]:
                raise RuntimeError(f"playback oracle failed: {report}")
    finally:
        if process is not None and process.poll() is None:
            process.terminate()
            try:
                process.wait(timeout=5)
            except subprocess.TimeoutExpired:
                process.kill()
                process.wait()
        node.destroy_node()
        rclpy.shutdown()


if __name__ == "__main__":
    main()
