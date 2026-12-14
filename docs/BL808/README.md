# BL808 外设与寄存器 HTML 文档

路径：`docs/BL808/`

## 打开方式

用浏览器打开：

- `docs/BL808/index.html` — 总览入口
- `usage/m1s_peripherals.html` — 本 SDK / M1s 外设使用情况
- `registers/index.html` — 完整寄存器位域表（69 模块）
- `rm/index.html` — 官方《BL808 参考手册》HTML（符号链接）

## 重新生成寄存器页

```bash
python3 docs/BL808/tools/gen_reg_docs.py
```

数据源：`bl808_e907_rtos/.../bl808_bsp_driver/regs/*_reg.h`
