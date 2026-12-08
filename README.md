[![Build Status](https://github.com/pqrs-org/cpp-process/workflows/CI/badge.svg)](https://github.com/pqrs-org/cpp-process/actions)
[![License](https://img.shields.io/badge/license-Boost%20Software%20License-blue.svg)](https://github.com/pqrs-org/cpp-process/blob/main/LICENSE.md)

# cpp-process

A utility of process handling.

## Requirements

cpp-process depends the following classes.

- [pqrs::dispatcher](https://github.com/pqrs-org/cpp-dispatcher)
- [pqrs::gsl](https://github.com/pqrs-org/cpp-gsl)
- [pqrs::signal_slot](https://github.com/pqrs-org/cpp-signal_slot)

## Install

Copy `include/pqrs` and `vendor/vendor/include` directories into your include directory.

## Refreshing vendored dependencies

Run the following command from the repository root.

```shell
make -C vendor update
```
