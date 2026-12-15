#include <pqrs/thread_wait.hpp>
#include <atomic>
#include <boost/ut.hpp>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <pqrs/process.hpp>
#include <pqrs/string.hpp>
#include <pthread.h>
#include <stdexcept>
#include <system_error>
#include <thread>
#include <type_traits>

namespace pqrs::process {
struct process_test_access final {
  static void fail_polling_thread_start(process& p, std::optional<pid_t>& spawned_pid) {
    p.run_impl([&](auto&&) -> std::thread {
      spawned_pid = p.get_pid();
      throw std::system_error(std::make_error_code(std::errc::resource_unavailable_try_again));
    });
  }
};
} // namespace pqrs::process

namespace {

void handle_sigusr1(int) {
}

void set_sigusr1_blocked(bool blocked) {
  sigset_t set;
  sigemptyset(&set);
  sigaddset(&set, SIGUSR1);
  pthread_sigmask(blocked ? SIG_BLOCK : SIG_UNBLOCK, &set, nullptr);
}

class scoped_sigusr1_handler final {
public:
  scoped_sigusr1_handler() {
    sigset_t empty_set;
    sigemptyset(&empty_set);
    pthread_sigmask(SIG_BLOCK, &empty_set, &old_mask_);

    struct sigaction action{};
    action.sa_handler = handle_sigusr1;
    sigemptyset(&action.sa_mask);
    sigaction(SIGUSR1, &action, &old_action_);
  }

  ~scoped_sigusr1_handler() {
    sigaction(SIGUSR1, &old_action_, nullptr);
    pthread_sigmask(SIG_SETMASK, &old_mask_, nullptr);
  }

private:
  struct sigaction old_action_{};
  sigset_t old_mask_{};
};

class scoped_sigchld_ignore final {
public:
  scoped_sigchld_ignore() {
    struct sigaction action{};
    action.sa_handler = SIG_IGN;
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGCHLD, &action, &old_action_) != 0) {
      throw std::system_error(errno, std::generic_category(), "sigaction");
    }
  }

  ~scoped_sigchld_ignore() {
    sigaction(SIGCHLD, &old_action_, nullptr);
  }

private:
  struct sigaction old_action_{};
};

template <typename F>
bool wait_until(F&& predicate,
                std::chrono::milliseconds timeout = std::chrono::milliseconds(3000)) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;

  while (std::chrono::steady_clock::now() < deadline) {
    if (predicate()) {
      return true;
    }

    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }

  return predicate();
}

} // namespace

int main() {
  using namespace boost::ut;
  using namespace boost::ut::literals;

  "process"_test = [] {
    auto time_source = std::make_shared<pqrs::dispatcher::hardware_time_source>();
    auto dispatcher = std::make_shared<pqrs::dispatcher::dispatcher>(time_source);

    {
      const auto wait = pqrs::make_thread_wait();
      std::string stdout;
      std::string stderr;
      int removed_callbacks = 0;
      bool stdout_called_on_dispatcher_thread = false;
      bool stderr_called_on_dispatcher_thread = false;
      bool exited_called_on_dispatcher_thread = false;
      pqrs::process::process p(dispatcher,
                               std::vector<std::string>{
                                   "/bin/sh",
                                   "-c",
                                   "echo hello; echo error >&2",
                               });
      expect(!p.connect({}).connected());
      auto removed_connection = p.connect({
          .stdout_received = [&](const auto&) {
            ++removed_callbacks;
          },
          .exited = [&](int) {
            ++removed_callbacks;
          },
      });
      expect(removed_connection.connected());
      removed_connection.reset();

      auto connection = p.connect({
          .stdout_received = [&p, &stdout, &stdout_called_on_dispatcher_thread](auto&& buffer) {
            stdout_called_on_dispatcher_thread = p.dispatcher_thread();
            for (const auto& c : *buffer) {
              stdout += c;
            }
          },
          .stderr_received = [&p, &stderr, &stderr_called_on_dispatcher_thread](auto&& buffer) {
            stderr_called_on_dispatcher_thread = p.dispatcher_thread();
            for (const auto& c : *buffer) {
              stderr += c;
            }
          },
          .exited = [&p, &exited_called_on_dispatcher_thread, wait](auto&&) {
            exited_called_on_dispatcher_thread = p.dispatcher_thread();
            wait->notify();
          },
      });
      p.run();
      std::cout << "pid: " << *(p.get_pid()) << std::endl;

      p.wait();
      wait->wait_notice();

      expect(stdout == "hello\n");
      expect(stderr == "error\n");
      expect(stdout_called_on_dispatcher_thread);
      expect(stderr_called_on_dispatcher_thread);
      expect(exited_called_on_dispatcher_thread);
      expect(removed_callbacks == 0);
    }

    {
      pqrs::process::process p(dispatcher,
                               std::vector<std::string>{
                                   "/usr/bin/yes",
                               });
      p.run();
      std::cout << "pid: " << *(p.get_pid()) << std::endl;

      p.kill(SIGHUP);
      p.wait();
    }

    // Sleep and kill

    {
      const auto hello_wait = pqrs::make_thread_wait();
      std::string stdout;
      std::string stderr;
      auto p = std::make_unique<pqrs::process::process>(dispatcher,
                                                        std::vector<std::string>{
                                                            "/bin/sh",
                                                            "-c",
                                                            "echo hello; sleep 30; echo world",
                                                        });
      auto connection = p->connect({
          .stdout_received = [&stdout, hello_wait](auto&& buffer) {
            for (const auto& c : *buffer) {
              stdout += c;
            }
            if (stdout == "hello\n") {
              hello_wait->notify();
            }
          },
          .stderr_received = [&stderr](auto&& buffer) {
            for (const auto& c : *buffer) {
              stderr += c;
            }
          },
      });
      p->run();
      std::cout << "pid: " << *(p->get_pid()) << std::endl;

      hello_wait->wait_notice();

      auto start = std::chrono::system_clock::now();

      p->kill(SIGKILL);
      p->wait();
      p = nullptr;

      auto end = std::chrono::system_clock::now();
      auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(end - start).count();

      expect(stdout == "hello\n");
      expect(stderr == "");
      expect(elapsed < 3000);
    }

    // Kill and wait automatically at destructor.

    {
      pqrs::process::process p(dispatcher,
                               std::vector<std::string>{
                                   "/usr/bin/yes",
                               });
      p.run();
      std::cout << "pid: " << *(p.get_pid()) << std::endl;
    }

    // Kill without wait (wait automatically at destructor)

    {
      pqrs::process::process p(dispatcher,
                               std::vector<std::string>{
                                   "/usr/bin/yes",
                               });
      p.run();
      std::cout << "pid: " << *(p.get_pid()) << std::endl;

      p.kill(SIGHUP);
    }

    // Multiple run is not allowed.

    {
      auto wait = pqrs::make_thread_wait();
      int run_failed_count = 0;

      pqrs::process::process p(dispatcher,
                               std::vector<std::string>{
                                   "/bin/echo",
                                   "hello",
                               });
      auto connection = p.connect({
          .run_failed = [&run_failed_count, wait] {
            ++run_failed_count;
            wait->notify();
          },
      });
      p.run();
      p.wait();

      p.run();
      wait->wait_notice();

      expect(run_failed_count == 1_i);
    }

    // Every concurrent wait call waits for the child to be reaped.

    {
      pqrs::process::process p(dispatcher,
                               std::vector<std::string>{
                                   "/bin/sh",
                                   "-c",
                                   "sleep 1",
                               });
      p.run();

      std::atomic<bool> returned_early{false};
      auto wait_for_exit = [&] {
        p.wait();
        if (p.get_pid()) {
          returned_early = true;
        }
      };
      std::thread t1(wait_for_exit);
      std::thread t2(wait_for_exit);

      t1.join();
      t2.join();
      expect(!returned_early.load());
    }

    // A running process is cleaned up before its dispatcher terminates.

    {
      auto local_time_source = std::make_shared<pqrs::dispatcher::hardware_time_source>();
      auto local_dispatcher = std::make_shared<pqrs::dispatcher::dispatcher>(local_time_source);
      auto p = std::make_unique<pqrs::process::process>(local_dispatcher,
                                                        std::vector<std::string>{
                                                            "/bin/sh",
                                                            "-c",
                                                            "sleep 30",
                                                        });
      p->run();
      expect(static_cast<bool>(p->get_pid()));

      auto start = std::chrono::system_clock::now();
      p = nullptr;
      auto end = std::chrono::system_clock::now();
      auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(end - start).count();

      expect(elapsed < 3000);
      local_dispatcher->terminate();
    }

    // EINTR while poll is waiting should not stop reading stdout.

    {
      scoped_sigusr1_handler sigusr1_handler;

      set_sigusr1_blocked(true);
      auto local_time_source = std::make_shared<pqrs::dispatcher::hardware_time_source>();
      auto local_dispatcher = std::make_shared<pqrs::dispatcher::dispatcher>(local_time_source);

      std::string stdout;
      std::atomic<bool> exited = false;

      set_sigusr1_blocked(false);
      pqrs::process::process p(local_dispatcher,
                               std::vector<std::string>{
                                   "/bin/sh",
                                   "-c",
                                   "sleep 0.2; kill -USR1 $PPID; sleep 0.2; echo poll-eintr",
                               });
      auto connection = p.connect({
          .stdout_received = [&stdout](auto&& buffer) {
            for (const auto& c : *buffer) {
              stdout += c;
            }
          },
          .exited = [&exited](auto&&) {
            exited = true;
          },
      });
      p.run();
      set_sigusr1_blocked(true);

      p.wait();
      expect(wait_until([&exited] {
        return exited.load();
      }));
      expect(stdout == "poll-eintr\n");

      // The process is destroyed before local_dispatcher at scope exit.
    }

    // EINTR while waitpid is waiting should not drop the exited signal.

    {
      scoped_sigusr1_handler sigusr1_handler;

      set_sigusr1_blocked(true);
      auto local_time_source = std::make_shared<pqrs::dispatcher::hardware_time_source>();
      auto local_dispatcher = std::make_shared<pqrs::dispatcher::dispatcher>(local_time_source);

      std::atomic<int> exit_code = -1;

      set_sigusr1_blocked(false);
      pqrs::process::process p(local_dispatcher,
                               std::vector<std::string>{
                                   "/bin/sh",
                                   "-c",
                                   "exec 1>&-; exec 2>&-; sleep 0.2; kill -USR1 $PPID; sleep 0.2; exit 7",
                               });
      auto connection = p.connect({
          .exited = [&exit_code](auto&& status) {
            exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : -2;
          },
      });
      p.run();
      set_sigusr1_blocked(true);

      p.wait();
      expect(wait_until([&exit_code] {
        return exit_code.load() != -1;
      }));
      expect(exit_code.load() == 7_i);

      // The process is destroyed before local_dispatcher at scope exit.
    }

    // SIGHUP will be ignored by program.

    {
      const auto hello_wait = pqrs::make_thread_wait();
      std::string stdout;
      std::string stderr;
      {
        pqrs::process::process p(dispatcher,
                                 std::vector<std::string>{
                                     "./build/hello",
                                 });
        auto connection = p.connect({
            .stdout_received = [&stdout, hello_wait](auto&& buffer) {
              for (const auto& c : *buffer) {
                stdout += c;
              }
              if (stdout == "hello\n") {
                hello_wait->notify();
              }
            },
            .stderr_received = [&stderr](auto&& buffer) {
              for (const auto& c : *buffer) {
                stderr += c;
              }
            },
            .run_failed = [] {
              std::cout << "run_failed" << std::endl;
            },
            .exited = [](auto&& status) {
              std::cout << "exited: " << status << std::endl;
            },
        });
        p.run();

        hello_wait->wait_notice();

        // SIGHUP is ignored.
        p.kill(SIGHUP);
      }

      expect(stdout == "hello\n");
      expect(stderr == "");
    }

    // stderr

    {
      const auto wait = pqrs::make_thread_wait();
      std::string stdout;
      std::string stderr;
      pqrs::process::process p(dispatcher,
                               std::vector<std::string>{
                                   "/bin/sh",
                                   "-c",
                                   "/not_found.sh"});
      auto connection = p.connect({
          .stdout_received = [&stdout](auto&& buffer) {
            for (const auto& c : *buffer) {
              stdout += c;
            }
          },
          .stderr_received = [&stderr](auto&& buffer) {
            for (const auto& c : *buffer) {
              stderr += c;
            }
          },
          .exited = [wait](auto&&) {
            wait->notify();
          },
      });
      p.run();
      std::cout << "pid: " << *(p.get_pid()) << std::endl;

      p.wait();
      wait->wait_notice();

      expect(stdout == "");
      expect(stderr == "/bin/sh: /not_found.sh: No such file or directory\n");
    }

    // stderr after stdout is closed

    {
      const auto wait = pqrs::make_thread_wait();
      std::string stdout;
      std::string stderr;
      pqrs::process::process p(dispatcher,
                               std::vector<std::string>{
                                   "/bin/sh",
                                   "-c",
                                   "echo hello; exec 1>&-; sleep 1; echo world >&2"});
      auto connection = p.connect({
          .stdout_received = [&stdout](auto&& buffer) {
            for (const auto& c : *buffer) {
              stdout += c;
            }
          },
          .stderr_received = [&stderr](auto&& buffer) {
            for (const auto& c : *buffer) {
              stderr += c;
            }
          },
          .exited = [wait](auto&&) {
            wait->notify();
          },
      });
      p.run();
      std::cout << "pid: " << *(p.get_pid()) << std::endl;

      p.wait();
      wait->wait_notice();

      expect(stdout == "hello\n");
      expect(stderr == "world\n");
    }

    // Empty argv

    {
      auto wait = pqrs::make_thread_wait();
      bool run_failed = false;
      bool exited = false;
      bool run_failed_called_on_dispatcher_thread = false;

      pqrs::process::process p(dispatcher, std::vector<std::string>{});
      auto connection = p.connect({
          .run_failed = [&p, &run_failed, &run_failed_called_on_dispatcher_thread, wait] {
            run_failed = true;
            run_failed_called_on_dispatcher_thread = p.dispatcher_thread();
            wait->notify();
          },
          .exited = [&exited](auto&&) {
            exited = true;
          },
      });
      p.run();

      wait->wait_notice();

      expect(run_failed);
      expect(run_failed_called_on_dispatcher_thread);
      expect(!exited);
      expect(!p.get_pid());
    }

    // Environment variable

    {
      const auto wait = pqrs::make_thread_wait();
      std::string stdout;
      std::string stderr;
      pqrs::process::process p(dispatcher,
                               std::vector<std::string>{
                                   "/bin/sh",
                                   "-c",
                                   "echo $HOME"});
      auto connection = p.connect({
          .stdout_received = [&stdout](auto&& buffer) {
            for (const auto& c : *buffer) {
              stdout += c;
            }
          },
          .stderr_received = [&stderr](auto&& buffer) {
            for (const auto& c : *buffer) {
              stderr += c;
            }
          },
          .exited = [wait](auto&&) {
            wait->notify();
          },
      });
      p.run();
      std::cout << "pid: " << *(p.get_pid()) << std::endl;

      p.wait();
      wait->wait_notice();

      pqrs::string::trim(stdout);
      std::cout << "stdout: `" << stdout << "`" << std::endl;

      expect(stdout != "");
      expect(stderr == "");
    }

    dispatcher->terminate();
    dispatcher = nullptr;
  };

  "output remains available after the child ignores SIGHUP"_test = [] {
    auto time_source = std::make_shared<pqrs::dispatcher::hardware_time_source>();
    auto dispatcher = std::make_shared<pqrs::dispatcher::dispatcher>(time_source);
    auto ready = pqrs::make_thread_wait();
    auto exited = pqrs::make_thread_wait();
    std::string output;
    int exit_status = 0;

    pqrs::process::process p(dispatcher,
                             {"/bin/sh", "-c", "trap '' HUP; echo ready; /bin/sleep 1.2; echo after"});
    auto connection = p.connect({
        .stdout_received = [&](const auto& buffer) {
          output.append(buffer->begin(), buffer->end());
          if (output == "ready\n") {
            ready->notify();
          }
        },
        .exited = [&](int status) {
          exit_status = status;
          exited->notify();
        },
    });
    p.run();
    expect(ready->wait_notice_for(std::chrono::seconds(5))) << fatal;
    p.kill(SIGHUP);
    expect(exited->wait_notice_for(std::chrono::seconds(5))) << fatal;
    p.wait();

    expect(output == "ready\nafter\n");
    expect(WIFEXITED(exit_status) && WEXITSTATUS(exit_status) == 0);
  };

  "one child cannot keep another child's output pipes open"_test = [] {
    auto time_source = std::make_shared<pqrs::dispatcher::hardware_time_source>();
    auto dispatcher = std::make_shared<pqrs::dispatcher::dispatcher>(time_source);
    auto exited = pqrs::make_thread_wait();
    std::string output;

    pqrs::process::process first(dispatcher, {"/bin/echo", "first"});
    auto connection = first.connect({
        .stdout_received = [&](const auto& buffer) {
          output.append(buffer->begin(), buffer->end());
        },
        .exited = [exited](int) {
          exited->notify();
        },
    });

    pqrs::process::process unrelated(dispatcher, {"/bin/sleep", "30"});
    unrelated.run();
    expect(unrelated.get_pid().has_value()) << fatal;

    first.run();
    const auto completed = exited->wait_notice_for(std::chrono::seconds(2));
    const auto unrelated_still_running = unrelated.get_pid().has_value();
    unrelated.kill(SIGKILL);
    unrelated.wait();
    first.wait();

    expect(completed) << fatal;
    expect(unrelated_still_running);
    expect(output == "first\n");
  };

  "process and execute handle an unavailable child status"_test = [] {
    scoped_sigchld_ignore ignore_sigchld;
    auto time_source = std::make_shared<pqrs::dispatcher::hardware_time_source>();
    auto dispatcher = std::make_shared<pqrs::dispatcher::dispatcher>(time_source);
    auto done = pqrs::make_thread_wait();
    std::error_code wait_error;
    bool exited = false;

    pqrs::process::process p(dispatcher, {"/usr/bin/true"});
    auto connection = p.connect({
        .exited = [&](int) {
          exited = true;
          done->notify();
        },
        .wait_failed = [&](const auto& error) {
          wait_error = error;
          done->notify();
        },
    });
    p.run();
    p.wait();

    expect(done->wait_notice_for(std::chrono::seconds(5))) << fatal;
    expect(!exited);
    expect(wait_error == std::errc::no_child_process);
    expect(!p.get_pid());

    pqrs::process::execute result({"/bin/echo", "hello"});
    expect(result.get_stdout() == "hello\n");
    expect(!result.get_exit_code());
  };

  "kill can stop a child after its output pipes close"_test = [] {
    auto time_source = std::make_shared<pqrs::dispatcher::hardware_time_source>();
    auto dispatcher = std::make_shared<pqrs::dispatcher::dispatcher>(time_source);
    auto ready = pqrs::make_thread_wait();
    auto done = pqrs::make_thread_wait();
    int exit_status = 0;

    pqrs::process::process p(dispatcher,
                             {"/bin/sh", "-c", "exec 2>&-; echo ready; exec 1>&-; exec /bin/sleep 5"});
    auto connection = p.connect({
        .stdout_received = [ready](const auto&) {
          ready->notify();
        },
        .exited = [&](int status) {
          exit_status = status;
          done->notify();
        },
    });
    p.run();
    expect(ready->wait_notice_for(std::chrono::seconds(5))) << fatal;
    p.kill(SIGTERM);
    p.wait();
    expect(done->wait_notice_for(std::chrono::seconds(5))) << fatal;
    expect(WIFSIGNALED(exit_status) && WTERMSIG(exit_status) == SIGTERM);
    expect(!p.get_pid());
  };

  "polling thread startup failure reaps the child before returning"_test = [] {
    auto time_source = std::make_shared<pqrs::dispatcher::hardware_time_source>();
    auto dispatcher = std::make_shared<pqrs::dispatcher::dispatcher>(time_source);
    pqrs::process::process p(dispatcher, {"/bin/sleep", "30"});
    std::optional<pid_t> spawned_pid;

    expect(throws<std::system_error>([&] {
      pqrs::process::process_test_access::fail_polling_thread_start(p, spawned_pid);
    }));
    expect(spawned_pid.has_value()) << fatal;
    expect(!p.get_pid());

    int status;
    const auto result = waitpid(*spawned_pid, &status, WNOHANG);
    const auto error = errno;
    expect(result == -1);
    expect(error == ECHILD);
  };

  "process notifications continue after subscriber exceptions"_test = [] {
    auto time_source = std::make_shared<pqrs::dispatcher::hardware_time_source>();
    auto dispatcher = std::make_shared<pqrs::dispatcher::dispatcher>(time_source);
    auto exited = pqrs::make_thread_wait();
    auto run_failed = pqrs::make_thread_wait();
    std::string stdout;
    std::string stderr;
    int exit_status = 0;

    pqrs::process::process p(dispatcher, {"/bin/sh", "-c", "echo hello; echo error >&2; exit 7"});
    auto throwing = p.connect({
        .stdout_received = [](const auto&) {
          throw std::runtime_error("stdout observer failed");
        },
        .stderr_received = [](const auto&) {
          throw 1;
        },
        .run_failed = [] {
          throw std::runtime_error("run_failed observer failed");
        },
        .exited = [](int) {
          throw std::runtime_error("exited observer failed");
        },
    });
    auto observer = p.connect({
        .stdout_received = [&](const auto& buffer) {
          static_assert(std::is_same_v<std::remove_cvref_t<decltype(buffer)>,
                                       std::shared_ptr<const std::vector<uint8_t>>>);
          stdout.append(buffer->begin(), buffer->end());
        },
        .stderr_received = [&](const auto& buffer) {
          static_assert(std::is_same_v<std::remove_cvref_t<decltype(buffer)>,
                                       std::shared_ptr<const std::vector<uint8_t>>>);
          stderr.append(buffer->begin(), buffer->end());
        },
        .run_failed = [run_failed] {
          run_failed->notify();
        },
        .exited = [&](int status) {
          exit_status = status;
          exited->notify();
        },
    });

    p.run();
    p.wait();
    expect(exited->wait_notice_for(std::chrono::seconds(5))) << fatal;
    expect(stdout == "hello\n");
    expect(stderr == "error\n");
    expect(WIFEXITED(exit_status) && WEXITSTATUS(exit_status) == 7);

    p.run();
    expect(run_failed->wait_notice_for(std::chrono::seconds(5)));
  };

  "an exit handler can destroy its process"_test = [] {
    auto time_source = std::make_shared<pqrs::dispatcher::hardware_time_source>();
    auto dispatcher = std::make_shared<pqrs::dispatcher::dispatcher>(time_source);
    auto p = std::make_unique<pqrs::process::process>(dispatcher, std::vector<std::string>{"/usr/bin/true"});
    auto submitted = pqrs::make_thread_wait();
    auto exited = pqrs::make_thread_wait();

    auto connection = p->connect({
        .exited = [&p, submitted, exited](int) {
          submitted->wait_notice();
          p.reset();
          exited->notify();
        },
    });

    p->run();
    submitted->notify();
    expect(exited->wait_notice_for(std::chrono::seconds(5))) << fatal;
    expect(p == nullptr);

    connection.reset();
    expect(!connection.connected());
  };

  "execute"_test = [] {
    {
      pqrs::process::execute e(std::vector<std::string>{
          "/bin/sh",
          "-c",
          "echo hello; echo error >&2; exit 3",
      });
      expect(3 == e.get_exit_code());
      expect("hello\n" == e.get_stdout());
      expect("error\n" == e.get_stderr());
    }

    {
      pqrs::process::execute e(std::vector<std::string>{
          "/bin/sh",
          "-c",
          "kill -HUP $$",
      });
      expect(std::nullopt == e.get_exit_code());
    }

    {
      pqrs::process::execute e(std::vector<std::string>{});
      expect(std::nullopt == e.get_exit_code());
      expect("" == e.get_stdout());
      expect("" == e.get_stderr());
    }
  };

  "system"_test = [] {
    // exit(0)
    {
      auto exit_code = pqrs::process::system("/bin/ls / > /dev/null");
      expect(0 == exit_code);
    }

    // exit(1)
    {
      auto exit_code = pqrs::process::system("/bin/ls /not_found >& /dev/null");
      expect(1 == exit_code);
    }

    // exit(127)
    {
      auto exit_code = pqrs::process::system("/not_found >& /dev/null");
      expect(127 == exit_code);
    }
  };

  return 0;
}
