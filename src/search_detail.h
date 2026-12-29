#pragma once

#include <QString>
#include <QVector>

#include <atomic>
#include <exception>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

namespace HolonightSearch::Detail {

struct Cancellation {
  const std::atomic_bool* flag = nullptr;
  std::stop_token stop;

  [[nodiscard]] bool requested() const {
    return stop.stop_requested() || (flag != nullptr && flag->load(std::memory_order_relaxed));
  }
};

struct Match {
  std::optional<qint64> score;
  QVector<int> positions;
};

Match matchTerm(const QString& term, const QString& original, const QString& haystack, bool positionsNeeded,
                const Cancellation& cancellation, bool useShortcut = true);

template <typename Work>
void runWorkers(int count, const std::atomic_bool* flag, Work work) {
  std::stop_source stop;
  const Cancellation cancellation{.flag = flag, .stop = stop.get_token()};
  std::mutex mutex;
  std::exception_ptr failure;
  auto run = [&](int worker) {
    try {
      work(worker, cancellation);
    } catch (...) {
      std::scoped_lock guard(mutex);
      if (!failure) {
        failure = std::current_exception();
        stop.request_stop();
      }
    }
  };
  {
    std::vector<std::jthread> threads;
    threads.reserve(static_cast<size_t>(count - 1));
    try {
      for (int worker = 1; worker < count; ++worker) {
        threads.emplace_back(run, worker);
      }
    } catch (...) {
      stop.request_stop();
      throw;
    }
    run(0);
  }
  if (failure) {
    std::rethrow_exception(failure);
  }
}

}  // namespace HolonightSearch::Detail
