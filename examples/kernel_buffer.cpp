#include <cstring>
#include <iostream>
#include <stdexcept>

#include "miniaccel/runtime.hpp"
using namespace miniaccel;
void check(Status s) {
  if (!s.ok()) throw std::runtime_error(s.message);
}
template <class T>
T get(Result<T> r) {
  check(r.status());
  return std::move(r).value();
}
int main() try {
  Runtime runtime;
  check(runtime.initialize());
  auto device = get(runtime.openDevice(BackendKind::Kernel));
  auto context = get(device->createContext());
  auto buffer = get(context->allocateBuffer(4097));
  std::memset(get(buffer->map()), 0xa5, buffer->size());
  check(buffer->unmap());
  auto data = static_cast<unsigned char*>(get(buffer->map()));
  for (size_t i = 0; i < buffer->size(); ++i)
    if (data[i] != 0xa5) throw std::runtime_error("pattern mismatch");
  auto first = get(context->createStream()),
       second = get(context->createStream());
  auto event = get(context->createEvent());
  Command delay{};
  delay.opcode = Opcode::Delay;
  delay.delay_ms = 10;
  auto a = get(first->submit(delay));
  check(event->record(*first));
  check(second->waitEvent(*event));
  auto b = get(second->submit({}));
  for (auto& t : {a, b})
    if (get(t->wait(10000)).state != TaskState::Completed)
      throw std::runtime_error("task failed");
  if (context->close().code != StatusCode::Busy)
    throw std::runtime_error("expected Busy");
  check(buffer->unmap());
  check(context->close());
  check(runtime.shutdown());
  std::cout << "Kernel DELAY -> Event -> NOP, application verified 4097 bytes, "
               "Busy -> unmap -> close PASS\n";
} catch (const std::exception& e) {
  std::cerr << "Kernel requires /dev/mini_accel, no fallback. " << e.what()
            << '\n';
  return 1;
}
