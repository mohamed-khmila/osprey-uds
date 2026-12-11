# MISRA C:2012 compliance notes

The portable core (`src/`, `include/osprey/`) is checked in CI with the
cppcheck MISRA C:2012 addon:

```bash
make misra
```

The check fails the build on any violation that is not listed below. This
file is the compliance argument: every deviation names the rule, its
category, where it applies, and why the deviation is safe.

> Note: cppcheck does not ship the MISRA rule texts (they are copyrighted),
> so its messages show rule numbers only. Rule names below are paraphrased.

## Scope

| Code | Checked | Why |
|---|---|---|
| `src/`, `include/osprey/` | MISRA addon + cppcheck warnings and style | the part that would ship in an ECU |
| `ecu/` | cppcheck warnings and style, `-Wconversion -Werror` | application example, same coding style |
| `platform/posix/`, tests, tools | compiler warnings only | host-only code using POSIX APIs |

## Project-wide deviations (advisory rules only)

### Rule 15.5 (advisory): a function should have a single point of exit

**Where:** the service handlers in `uds_server.c` and the guard clauses of
`isotp.c`, `dtc.c` and `image.c`.

**Why:** ISO 14229-1 defines a strict *order* in which negative response
codes are evaluated (length before security, security before conditions,
and so on). Writing each check as an early `return UDS_NRC_...` makes that
order readable top to bottom and reviewable against the standard. The
single-exit form would need a cascade of nested `if` blocks or a status
variable threaded through every check, which is harder to review and easier
to get wrong. No resources are acquired in these functions, so an early
return cannot leak anything.

### Rule 8.7 (advisory): objects and functions referenced in only one translation unit should have internal linkage

**Where:** public API functions such as `dtc_reset_all()`,
`isotp_stmin_to_ms()`, `uds_compute_key()`.

**Why:** they are part of the library's public interface (declared in
`include/osprey/*.h`) and are used by the ECU application, the platform
layer or the tests, which the addon does not analyse together with the core.

### Rule 2.5 (advisory): a project should not contain unused macro definitions

**Where:** constants in the public headers, for example `OSP_CAN_EFF_FLAG`,
`UDS_SID_*`, `DTC_*` status bits.

**Why:** they define the protocol vocabulary for users of the library; not
every constant is used by the core itself.

## Local deviations

### Rule 11.8 (required): a cast shall not remove a const or volatile qualifier

**Where:** `svc_clear_dtc()` in `src/uds_server.c`, one inline
suppression.

**Why:** false positive. No cast is written: the server's configuration is
`const uds_server_config_t *`, and its member is a pointer to a mutable DTC
store (`dtc_store_t *`). Passing that pointer to `dtc_clear()` does not
remove any qualifier from the pointed-to object.

## Style choices that are not deviations

* Variables are declared at the top of their block, in the style of many
  MISRA code bases; cppcheck's `variableScope` suggestion is therefore
  disabled.
* No dynamic memory allocation, no recursion, no floating point, no
  `<stdio.h>` in the core.
* Every `switch` has a `default`, every `if ... else if` chain ends in an
  `else`, unsigned literals carry a `u` suffix, and every function result
  that is deliberately ignored is cast to `(void)`.
