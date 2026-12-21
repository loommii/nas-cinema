import { defineSiteConfig } from 'valaxy'

export default defineSiteConfig({
  // 开源仓 GitHub Pages 地址；sitemap / RSS / canonical 用它。
  url: 'https://loommii.github.io/nas-cinema/',
  // 官方多语言约定：默认语言（root）为英文，中文放在 /zh/ 前缀下（见 valaxy.config.ts 的 locales）。
  lang: 'en',
  languages: ['en', 'zh-CN'],
  timezone: 'Asia/Shanghai',
  title: '$locale:site.title',
  favicon: '/logo.png',
  description: '$locale:site.description',
  author: {
    name: 'NAS Cinema',
    avatar: '/logo.png',
  },
  social: [
    {
      name: 'GitHub',
      link: 'https://github.com/loommii/nas-cinema',
      icon: 'i-ri-github-line',
      color: '#24292f',
    },
  ],
  search: {
    enable: true,
    provider: 'local',
  },
  llms: {
    enable: false,
  },
})
