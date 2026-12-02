# 安全策略 / Security Policy

本项目是研究/演示性质的边缘推理加速器，不处理敏感数据，但以下情形仍欢迎报告：

- 仓库中意外包含凭据、密钥或非公开材料（历史提交也算）。
- 板端服务（`ir_infer --port 5000`，TCP 明文协议）被用于非隔离网络时的滥用风险——请勿把它直接暴露在公网。

## 如何报告

请使用 GitHub 的 **Private vulnerability reporting**（仓库 Security 标签 → Report a vulnerability），或在 Issue 中不要公开细节、仅留言请求私密渠道。
