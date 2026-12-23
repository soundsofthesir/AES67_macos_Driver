// Which low replies move the path delay too far in the new test, by case
#define main testMain
#include "Tests/TestPtpServoGaps.cpp"
#undef main
int main() {
    for (const double ppm : {-10.0, -5.0}) for (const int after : {2, 6, 10, 15, 20}) for (const uint64_t low : {150, 200, 250, 300, 400}) {
        double most = 0; int over = 0;
        for (uint32_t seed = 1; seed <= 20; ++seed) { const double m = movedByLowReplyUs({ppm, after, low}, seed); most = std::max(most, m); over += m > 55; }
        std::cout << "PROBE " << ppm << " " << after << " " << low << " most " << most << " over " << over << std::endl;
    }
}
