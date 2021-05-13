#ifndef REPORT_HPP
#define REPORT_HPP

#include <string>

/*
 * Report something that the simulation did (lost sectors, lost directory
 * changes, ...).  Reports go to stdout, and are also remembered so that a
 * crash snapshot can include everything that a replay stopping at the same
 * point would have printed.
 */
void report(const std::string& message);

// Everything reported so far.
const std::string& report_history();

// Whether reports are also printed to stdout (default true).
void report_to_stdout(bool enabled);

#endif
