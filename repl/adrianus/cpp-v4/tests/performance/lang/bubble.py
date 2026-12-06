n = 40
repeats = 80


def bubble(a):
    i = 0
    while i < n:
        j = 0
        while j < n - i - 1:
            if a[j] > a[j + 1]:
                tmp = a[j]
                a[j] = a[j + 1]
                a[j + 1] = tmp
            j = j + 1
        i = i + 1


a = [0] * n
r = 0
while r < repeats:
    i = 0
    while i < n:
        a[i] = n - i
        i = i + 1
    bubble(a)
    r = r + 1
s = 0
i = 0
while i < n:
    s = s + a[i]
    i = i + 1
print(a[0])
print(a[39])
print(s)
