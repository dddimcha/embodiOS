# Can your controller and model share one board?

A gripper opens reliably on an idle board. Add an on-device model and it sometimes opens late. Before you redesign the controller, you need to know where the time went.

We’re looking for robotics teams with **one board, one control loop and one timing problem** for a paid engineering pilot. The first use case is a tabletop gripper. The same method applies to other bench actuators with a measurable response.

## The decision

Can you keep both workloads on the board, change the scheduling or I/O path, or justify a separate controller? We agree on the timing budget and failure criteria before testing. A result that rules out sharing the board is useful too.

## What you get

1. **A repeatable workload.** We scope a board and model together, then agree on a synthetic input trace, response markers and a baseline from your existing setup. We check porting feasibility before quoting.
2. **A timing report.** Compare control alone, model loading, active generation and a deliberately paused model task. Separate sensor processing, command delivery and observed motion. Record missed deadlines, worst cases, false activations and missed releases alongside median and p99. Missing measurements stay marked as unknown.
3. **A regression test.** Receive the harness, versioned configuration, raw timestamps, instructions for rerunning the test and a recommendation for the next design iteration.

The pilot covers a controlled engineering bench. Hardware support and the measurement setup are agreed for each engagement. The open-source kernel remains available under Apache 2.0. Integration and measurement work are the paid service.

## Discuss a pilot

Email [contact@embodios.dev](mailto:contact@embodios.dev?subject=embodiOS%20bench%20pilot) with your board, model, control period and one example of a missed response. A short description is enough. Keep personal data, clinical records and proprietary traces out of public issues.

For an open-source reproduction, start with the [QEMU quickstart](QUICKSTART.md). The simulator exercises the software path. Physical timing and fault behavior need separate bench measurements.
