#!/usr/bin/env python3
"""Generate independent reference cases for the dynamic-batch MLP fixture."""

import struct
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
OUTPUT = ROOT / "tests" / "data" / "mlp_python_reference.txt"
INPUT_SIZE = 128
HIDDEN_SIZE = 256
OUTPUT_SIZE = 128


def float32(value: float) -> float:
    return struct.unpack("<f", struct.pack("<f", value))[0]


def weights(count: int, multiplier: int, modulus: int) -> list[float]:
    return [
        float32((((index * multiplier) % modulus) - modulus // 2) / 128.0)
        for index in range(count)
    ]


def infer_reference(inputs: list[float]) -> list[float]:
    first_weights = weights(INPUT_SIZE * HIDDEN_SIZE, 17, 31)
    second_weights = weights(HIDDEN_SIZE * OUTPUT_SIZE, 13, 37)
    hidden = []
    for column in range(HIDDEN_SIZE):
        value = sum(
            inputs[row] * first_weights[row * HIDDEN_SIZE + column]
            for row in range(INPUT_SIZE)
        )
        hidden.append(float32(max(value, 0.0)))

    output = []
    for column in range(OUTPUT_SIZE):
        value = sum(
            hidden[row] * second_weights[row * OUTPUT_SIZE + column]
            for row in range(HIDDEN_SIZE)
        )
        output.append(float32(value))
    return output


def make_input(multiplier: int, modulus: int, midpoint: int, divisor: int) -> list[float]:
    return [
        float32(((index * multiplier) % modulus - midpoint) / divisor)
        for index in range(INPUT_SIZE)
    ]


def main() -> None:
    cases = {
        "batch_one": [
            make_input(7, 19, 9, 8),
        ],
        "batch_three": [
            make_input(7, 19, 9, 8),
            make_input(11, 23, 11, 10),
            make_input(5, 17, 8, 9),
        ],
    }

    with OUTPUT.open("w", encoding="utf-8", newline="\n") as reference_file:
        for name, inputs in cases.items():
            for input_values in inputs:
                expected = infer_reference(input_values)
                values = (*input_values, *expected)
                reference_file.write(
                    name + " " + " ".join(format(value, ".9g") for value in values) + "\n"
                )


if __name__ == "__main__":
    main()
