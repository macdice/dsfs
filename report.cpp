#include "report.hpp"

#include <iostream>

static std::string history;
static bool to_stdout = true;

void
report(const std::string& message)
{
	history += message;
	history += '\n';
	if (to_stdout)
		std::cout << message << '\n';
}

const std::string&
report_history()
{
	return history;
}

void
report_to_stdout(bool enabled)
{
	to_stdout = enabled;
}
