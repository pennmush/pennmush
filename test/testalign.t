run tests:
test('align.1', $god, 'think align(3 3,foo,bar)', '^foo bar$');
test('align.2', $god, 'think align(>3 <3,a,b)', '^  a b$');
test('align.3', $god, 'think strlen(align(1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1,x,x,x,x,x,x,x,x,x,x,x,x,x,x,x,x,x,x,x,x,x,x,x,x,x,x,x,x,x,x,x,x))', '^63$');
test('align.4', $god, 'think align(1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1,x,x,x,x,x,x,x,x,x,x,x,x,x,x,x,x,x,x,x,x,x,x,x,x,x,x,x,x,x,x,x,x,x)', '^#-1 TOO MANY COLUMNS FOR ALIGN$');
test('align.5', $god, 'think lalign(1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1,x x x x x x x x x x x x x x x x x x x x x x x x x x x x x x x x x)', '^#-1 TOO MANY COLUMNS FOR ALIGN$');
