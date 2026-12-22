// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
#include "test.h"

// Run the test suite.
// Time O(tests + T), space O(S) (including test bodies).
int main() { return testing::runAll(); }
