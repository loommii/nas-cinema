import type { PressTheme } from 'valaxy-theme-press'
import { defineValaxyConfig } from 'valaxy'

// 默认语言（英文，root）的导航与侧栏；中文在 locales.zh.themeConfig 里覆盖。
const navEn: PressTheme.NavItem[] = [
  { text: 'Home', link: '/' },
  { text: 'Installation', link: '/guide/install' },
  { text: 'FAQ', link: '/guide/faq' },
  { text: 'Changelog', link: '/guide/changelog' },
  { text: 'Privacy', link: '/privacy' },
]

const sidebarEn: PressTheme.Sidebar = {
  '/guide/': [
    {
      text: 'Guide',
      items: [
        { text: 'Installation', link: '/guide/install' },
        { text: 'FAQ', link: '/guide/faq' },
        { text: 'Changelog', link: '/guide/changelog' },
      ],
    },
  ],
}

const navZh: PressTheme.NavItem[] = [
  { text: '首页', link: '/zh/' },
  { text: '安装指南', link: '/zh/guide/install' },
  { text: '常见问题', link: '/zh/guide/faq' },
  { text: '更新说明', link: '/zh/guide/changelog' },
  { text: '隐私政策', link: '/zh/privacy' },
]

const sidebarZh: PressTheme.Sidebar = {
  '/zh/guide/': [
    {
      text: '使用指南',
      items: [
        { text: '安装指南', link: '/zh/guide/install' },
        { text: '常见问题', link: '/zh/guide/faq' },
        { text: '更新说明', link: '/zh/guide/changelog' },
      ],
    },
  ],
}

export default defineValaxyConfig<PressTheme.Config>({
  theme: 'press',
  // GitHub Pages 项目页部署在 /nas-cinema/ 子路径下。
  vite: {
    base: '/nas-cinema/',
    // 多语言 SSG 逐页渲染：各页语言靠共享 i18n 在渲染时切换，
    // 并发渲染会互相覆盖，导致个别页面 <html lang> / 标题串成另一种语言。
    ssgOptions: {
      concurrency: 1,
    },
  },
  themeConfig: {
    logo: '/logo.png',
    colors: {
      primary: '#1F7A8C',
    },
    nav: navEn,
    sidebar: sidebarEn,
    footer: {
      message: 'NAS Cinema · Works with fnOS media servers',
      copyright: 'Open source under AGPL-3.0',
    },
    editLink: {
      pattern: 'https://github.com/loommii/nas-cinema/edit/main/website/:path',
      text: 'Edit this page on GitHub',
    },
    // 默认语言英文在根路径（root），中文在 /zh/ 前缀下（页面在 pages/zh/）。
    i18nRouting: true,
    locales: {
      root: {
        label: 'English',
        lang: 'en',
      },
      zh: {
        label: '简体中文',
        lang: 'zh-CN',
        link: '/zh/',
        themeConfig: {
          nav: navZh,
          sidebar: sidebarZh,
          footer: {
            message: 'NAS 影院 · 兼容飞牛影视服务器',
            copyright: '基于 AGPL-3.0 开源',
          },
          editLink: {
            pattern: 'https://github.com/loommii/nas-cinema/edit/main/website/:path',
            text: '在 GitHub 上编辑此页',
          },
        },
      },
    },
  },
  unocss: {
    safelist: [
      'i-ri-gamepad-line',
      'i-ri-4k-line',
      'i-ri-tv-2-line',
      'i-ri-shield-keyhole-line',
      'i-ri-download-line',
      'i-ri-book-open-line',
    ],
  },
})
