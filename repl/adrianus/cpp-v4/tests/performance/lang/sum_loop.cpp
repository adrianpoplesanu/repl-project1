#include <iostream>

int main() {
    int rep = 0;
    int total = 0;
    while (rep < 40) {
        int i = 0;
        int s = 0;
        while (i < 25000) {
            s = s + (i % 100);
            i = i + 1;
        }
        total = total + (s % 97);
        rep = rep + 1;
    }
    std::cout << total << '\n';
    return 0;
}
