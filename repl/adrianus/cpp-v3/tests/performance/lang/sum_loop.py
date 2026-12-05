rep = 0
total = 0
while rep < 40:
    i = 0
    s = 0
    while i < 25000:
        s = s + (i % 100)
        i = i + 1
    total = total + (s % 97)
    rep = rep + 1
print(total)
