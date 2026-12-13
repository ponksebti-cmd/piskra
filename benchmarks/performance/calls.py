def step(a, i):
    return a + i % 97

a = 0
for i in range(300_000):
    a = step(a, i)
print(a)
