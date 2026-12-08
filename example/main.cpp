#include <iostream>
#include <pqrs/process.hpp>

int main() {
  //
  // /bin/ls
  //

  {
    pqrs::process::execute e(std::vector<std::string>{
        "/bin/ls",
        "/",
        "/not_found",
    });
    std::cout << "stdout: " << e.get_stdout() << std::endl;
    std::cout << "stderr: " << e.get_stderr() << std::endl;
    if (auto exit_code = e.get_exit_code()) {
      std::cout << "exit_code: " << *exit_code << std::endl;
    }
  }

  //
  // /usr/bin/top
  //

  {
    auto time_source = std::make_shared<pqrs::dispatcher::hardware_time_source>();
    auto dispatcher = std::make_shared<pqrs::dispatcher::dispatcher>(time_source);

    pqrs::process::process p(dispatcher,
                             std::vector<std::string>{
                                 "/usr/bin/top",
                                 "-l",
                                 "0",
                                 "-n",
                                 "3",
                             });
    auto connection = p.connect({
        .stdout_received = [](auto&& buffer) {
          std::cout << "stdout: ";
          for (const auto& c : *buffer) {
            std::cout << c;
          }
          std::cout << std::endl;
        },
        .stderr_received = [](auto&& buffer) {
          std::cout << "stderr: ";
          for (const auto& c : *buffer) {
            std::cout << c;
          }
          std::cout << std::endl;
        },
        .run_failed = [] {
          std::cout << "run_failed" << std::endl;
        },
        .exited = [](auto&& status) {
          std::cout << "exited: " << status << std::endl;
        },
        .wait_failed = [](const auto& error) {
          std::cerr << "wait_failed: " << error.message() << std::endl;
        },
    });
    p.run();
    p.wait();

    dispatcher->terminate();
    dispatcher = nullptr;
  }

  return 0;
}
