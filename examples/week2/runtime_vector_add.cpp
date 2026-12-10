#include <cmath>
#include <cstring>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <vector>

#include "miniaccel/runtime.hpp"

namespace {
using miniaccel::Buffer;
using miniaccel::Command;
using miniaccel::Opcode;
using miniaccel::Result;
using miniaccel::Status;
void Require(const Status& status) {
  if (!status.ok()) throw std::runtime_error(status.message);
}
template <class T>
T Require(Result<T> result) {
  if (!result.ok()) throw std::runtime_error(result.status().message);
  return std::move(result).value();
}
Command Copy(const std::shared_ptr<Buffer>& source,
             const std::shared_ptr<Buffer>& destination) {
  Command command;
  command.opcode = Opcode::Copy;
  command.buffers = {source, destination};
  command.bytes = source->size();
  return command;
}
}  // namespace

int main() {
  try {
    using miniaccel::BackendKind;
    using miniaccel::Runtime;
    constexpr size_t kElements = 1024;
    constexpr size_t kBytes = kElements * sizeof(float);
    std::vector<float> host_a(kElements), host_b(kElements);
    for (size_t i = 0; i < kElements; ++i) {
      host_a[i] = static_cast<float>(i) * 0.25f;
      host_b[i] = 2.0f - static_cast<float>(i) * 0.125f;
    }
    Runtime runtime;
    Require(runtime.initialize());
    auto device = Require(runtime.openDevice(BackendKind::Cpu));
    auto context = Require(device->createContext());
    auto stream = Require(context->createStream());
    auto stage_a = Require(context->allocateBuffer(kBytes));
    auto stage_b = Require(context->allocateBuffer(kBytes));
    auto input_a = Require(context->allocateBuffer(kBytes));
    auto input_b = Require(context->allocateBuffer(kBytes));
    auto output = Require(context->allocateBuffer(kBytes));
    auto stage_result = Require(context->allocateBuffer(kBytes));
    std::memcpy(Require(stage_a->map()), host_a.data(), kBytes);
    std::memcpy(Require(stage_b->map()), host_b.data(), kBytes);
    Require(stage_a->unmap());
    Require(stage_b->unmap());

    // These are software copies between CPU Buffers, not hardware DMA.
    Require(stream->submit(Copy(stage_a, input_a)));
    Require(stream->submit(Copy(stage_b, input_b)));
    Command add;
    add.opcode = Opcode::VectorAdd;
    add.buffers = {input_a, input_b, output};
    add.bytes = kBytes;
    auto task = Require(stream->submit(add));
    Require(stream->submit(Copy(output, stage_result)));
    Require(stream->synchronize(5000));
    auto* result = static_cast<const float*>(Require(stage_result->map()));
    for (size_t i = 0; i < kElements; ++i) {
      const float expected = host_a[i] + host_b[i];
      if (std::fabs(result[i] - expected) > 1e-6f + 1e-5f * std::fabs(expected))
        throw std::runtime_error("vector result mismatch");
    }
    Require(stage_result->unmap());
    std::cout << "CPU Runtime VectorAdd passed; task sequence="
              << task->token().sequence << ", elements=" << kElements << '\n';
    Require(context->close());
    Require(runtime.shutdown());
    return 0;
  } catch (const std::exception& error) {
    std::cerr << "Runtime demo failed: " << error.what() << '\n';
    return 1;
  }
}
