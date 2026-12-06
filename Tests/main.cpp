#include "RealTimeTestFramework.h"
#include <iostream>

int main() {
    // Create and register tests
    AES67::RealTimeTestFramework& framework = AES67::RealTimeTestFramework::getInstance();
    
    framework.registerTest(std::make_unique<AES67::AllocationTest>());
    framework.registerTest(std::make_unique<AES67::LatencyTest>());
    framework.registerTest(std::make_unique<AES67::JitterBufferTest>());
    framework.registerTest(std::make_unique<AES67::PLLStabilityTest>());
    framework.registerTest(std::make_unique<AES67::ThreadSafetyTest>());
    
    std::cout << "Running AES67 macOS Driver Real-Time Tests...\n";
    
    // Run all tests
    auto results = framework.runAllTests();
    
    // Print results
    framework.printResults(results);
    
    int passed = 0;
    for (const auto& result : results) {
        if (result.passed) {
            passed++;
        }
    }
    std::cout << "Test Summary: " << passed << "/" << results.size() << " tests passed\n";

    return 0;
}