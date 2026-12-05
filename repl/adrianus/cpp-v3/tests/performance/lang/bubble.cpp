#include <iostream>
#include <vector>

int main() {
    const int n = 40;
    const int repeats = 80;
    std::vector<int> a(n, 0);
    int r = 0;
    while (r < repeats) {
        int i = 0;
        while (i < n) {
            a[i] = n - i;
            i = i + 1;
        }
        i = 0;
        while (i < n) {
            int j = 0;
            while (j < n - i - 1) {
                if (a[j] > a[j + 1]) {
                    int tmp = a[j];
                    a[j] = a[j + 1];
                    a[j + 1] = tmp;
                }
                j = j + 1;
            }
            i = i + 1;
        }
        r = r + 1;
    }
    int s = 0;
    int i = 0;
    while (i < n) {
        s = s + a[i];
        i = i + 1;
    }
    std::cout << a[0] << '\n';
    std::cout << a[39] << '\n';
    std::cout << s << '\n';
    return 0;
}
